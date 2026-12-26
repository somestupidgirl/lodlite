#include "lod/CloneLoader.h"

#include "engine/Frame.h"
#include "engine/HavokThread.h"
#include "util/Profile.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace lodlite::lod
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		// Per-frame main-thread budgets for detaching old clones and delivering ready clones
		// so cell/world transitions do not spike frame times.
		constexpr std::size_t kMaxDetachPerFrame = 64;
		constexpr std::size_t kMaxDeliverPerFrame = 32;
		constexpr double kMaxDeliverMsPerFrame = 2.0;

		struct PendingJob
		{
			CloneRequest req;
			std::function<void(CloneResult)> onReady;
		};

		struct CompletedJob
		{
			CloneResult result;
			std::string model;
			const RE::TESBoundObject* base = nullptr;
			bool applyTextureSwaps = false;
			std::vector<RE::NiSourceTexturePtr> prewarmedTextures;  // keeps background-loaded MODS textures pinned until main-thread ApplyTextureSwaps
			std::function<bool()> isLive;
			std::function<void(CloneResult)> onReady;
		};

		// Pre-loads every non-empty texture slot of a_base's MODS alternate texture sets into
		// Skyrim's texture cache on the background Havok loader thread so main-thread
		// TESModelTextureSwap::Apply (required for CS TruePBR's non-thread-local currentTextureSet)
		// hits warm memory (~0.01 ms) instead of stalling 15-40 ms on synchronous DDS I/O.
		void PrewarmTextureSwaps(const RE::TESBoundObject* a_base, std::vector<RE::NiSourceTexturePtr>& a_out)
		{
			if (!a_base)
				return;
			auto* model = skyrim_cast<RE::TESModel*>(const_cast<RE::TESBoundObject*>(a_base));
			auto* swap = model ? model->GetAsModelTextureSwap() : nullptr;
			if (!swap || !swap->alternateTextures || swap->numAlternateTextures == 0)
				return;

			std::vector<const RE::BGSTextureSet*> seen;
			seen.reserve(swap->numAlternateTextures);
			for (std::uint32_t i = 0; i < swap->numAlternateTextures; ++i) {
				const auto& alt = swap->alternateTextures[i];
				if (alt.index3D == static_cast<std::uint32_t>(-1) || !alt.textureSet)
					continue;
				if (std::ranges::find(seen, alt.textureSet) != seen.end())
					continue;
				seen.push_back(alt.textureSet);

				auto* ts = static_cast<RE::BSTextureSet*>(alt.textureSet);
				for (std::uint32_t slot = 0; slot < RE::BSTextureSet::Textures::kUsedTotal; ++slot) {
					const auto texSlot = static_cast<RE::BSTextureSet::Texture>(slot);
					const char* path = ts->GetTexturePath(texSlot);
					if (!path || !*path)
						continue;
					RE::NiSourceTexturePtr tex;
					ts->SetTexture(texSlot, tex);
					if (tex)
						a_out.push_back(std::move(tex));
				}
			}
		}

		bool isOrderedNode(const RE::NiAVObject* a_obj)
		{
			for (const auto* r = a_obj->GetRTTI(); r; r = r->GetBaseRTTI()) {
				if (const char* name = r->GetName(); name && std::strcmp(name, "BSOrderedNode") == 0)
					return true;
			}
			return false;
		}

		// Clones a model from BSModelDB, keeps its BSFadeNode root flagged kIgnoreFade so shapes
		// reading fade from the root never crash or fade out, drops Havok collision objects, and
		// counts BSOrderedNode instances (each consumes one of Skyrim's 512 alpha-group slots).
		RE::NiPointer<RE::NiNode> LoadCopy(const std::string& a_model, std::uint32_t& a_orderedNodes)
		{
			a_orderedNodes = 0;
			RE::NiPointer<RE::NiNode> loaded;
			const RE::BSModelDB::DBTraits::ArgsType args{};
			if (RE::BSModelDB::Demand(a_model.c_str(), loaded, args) != RE::BSResource::ErrorCode::kNone || !loaded)
				return nullptr;
			RE::NiPointer<RE::NiObject> copy(loaded->Clone());
			RE::NiPointer<RE::NiNode> root(copy ? copy->AsNode() : nullptr);
			if (!root)
				return nullptr;
			if (auto* fade = root->AsFadeNode()) {
				fade->GetFlags().set(RE::NiAVObject::Flag::kIgnoreFade);
				fade->GetFadeAmount() = 1.0f;
				fade->GetRuntimeData().currentFade = 1.0f;
			}
			RE::BSVisit::TraverseScenegraphObjects(root.get(), [&](RE::NiAVObject* o) {
				o->collisionObject.reset();
				if (isOrderedNode(o))
					++a_orderedNodes;
				return RE::BSVisit::BSVisitControl::kContinue;
			});
			return root;
		}

		class Loader
		{
		public:
			void EnsureInstalled()
			{
				if (installed_.exchange(true))
					return;
				engine::AddFrameCallback([this] { Pump(); });
			}

			bool Failed() const { return failed_.load(std::memory_order_acquire); }

			void Enqueue(CloneRequest a_req, std::function<void(CloneResult)> a_onReady)
			{
				if (Failed())
					return;
				{
					std::lock_guard lock(mutex_);
					if (a_req.priority)
						jobs_.push_front({ std::move(a_req), std::move(a_onReady) });
					else
						jobs_.push_back({ std::move(a_req), std::move(a_onReady) });
				}
				wake_.notify_one();
			}

			void EnqueueDetach(RE::NiPointer<RE::NiNode> a_node)
			{
				if (!a_node)
					return;
				std::lock_guard lock(detachMutex_);
				detaches_.push_back(std::move(a_node));
			}

			std::size_t Queued()
			{
				std::lock_guard lock(mutex_);
				return jobs_.size();
			}

		private:
			void Pump()
			{
				// Started from the first frame, not at plugin load: Havok's memory system exists by then.
				if (!started_) {
					started_ = true;
					std::thread([this] { Work(); }).detach();
				}

				// 1. Drain deferred scene-graph detaches strictly on the main thread after render, budgeted.
				const auto t0 = Clock::now();
				std::size_t detached = 0;
				{
					prof::Scope detachScope(prof::Bucket::kDetach, 0);
					while (detached < kMaxDetachPerFrame) {
						RE::NiPointer<RE::NiNode> n;
						{
							std::lock_guard lock(detachMutex_);
							if (detaches_.empty())
								break;
							n = std::move(detaches_.front());
							detaches_.pop_front();
						}
						if (n) {
							const bool profOn = prof::Enabled();
							std::string nodeName, parentName;
							Clock::time_point td0{}, td1{}, td2{}, td3{};
							if (profOn) {
								nodeName = n->name.c_str() ? n->name.c_str() : "(unnamed)";
								parentName = (n->parent && n->parent->name.c_str()) ? n->parent->name.c_str() : "(none)";
								td0 = Clock::now();
							}
							{
								prof::Scope waterScope(prof::Bucket::kWaterUnreg, 0);
								UnregisterWaterShapes(*n);
							}
							if (profOn)
								td1 = Clock::now();
							if (n->parent)
								n->parent->DetachChild(n.get());
							if (profOn)
								td2 = Clock::now();
							n.reset();  // explicit destruction timed separately from DetachChild
							if (profOn) {
								td3 = Clock::now();
								const double totalMs = std::chrono::duration<double, std::milli>(td3 - td0).count();
								if (totalMs >= 1.0) {
									const double wMs = std::chrono::duration<double, std::milli>(td1 - td0).count();
									const double dcMs = std::chrono::duration<double, std::milli>(td2 - td1).count();
									const double delMs = std::chrono::duration<double, std::milli>(td3 - td2).count();
									prof::NoteSlowest("detach", nodeName, totalMs);
									logger::info("prof: slow detach {:.2f}ms (water={:.2f} detachChild={:.2f} destroy={:.2f}) parent=\"{}\" node=\"{}\"",
										totalMs, wMs, dcMs, delMs, parentName, nodeName);
								}
							}
						}
						++detached;
						const double elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
						if (elapsedMs >= kMaxDeliverMsPerFrame)
							break;
					}
					detachScope.SetCount(static_cast<std::uint32_t>(detached));
				}

				// 2. Deliver completed loads up to the remaining per-frame budget.
				std::size_t delivered = 0;
				{
					prof::Scope deliverScope(prof::Bucket::kDeliver, 0);
					while (delivered < kMaxDeliverPerFrame) {
						if (delivered > 0 || detached > 0) {
							const double elapsedMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
							if (elapsedMs >= kMaxDeliverMsPerFrame)
								break;
						}
						CompletedJob done;
						{
							std::lock_guard lock(mutex_);
							if (ready_.empty())
								break;
							done = std::move(ready_.front());
							ready_.pop_front();
						}
						if (done.result.node && done.base && done.applyTextureSwaps && (!done.isLive || done.isLive())) {
							prof::Scope swapScope(prof::Bucket::kSwap, 0);
							done.result.swappedShapes = ApplyTextureSwaps(*done.result.node, done.base);
							if (done.result.swappedShapes > 0) {
								swapScope.SetCount(1);
								if (prof::Enabled())
									prof::NoteSlowest("swap", done.model, swapScope.ElapsedMs());
							}
						}
						if (done.onReady)
							done.onReady(std::move(done.result));
						++delivered;
					}
					deliverScope.SetCount(static_cast<std::uint32_t>(delivered));
				}
			}

			void Work()
			{
				engine::HavokThreadScope havok("lodlite clone loader");
				if (!havok.ok()) {
					logger::error("loader: no Havok memory router on loader thread; background model loading disabled");
					failed_.store(true, std::memory_order_release);
					std::lock_guard lock(mutex_);
					jobs_.clear();
					return;
				}
				logger::info("loader: Havok loader thread started");
				std::unordered_set<RE::FormID> warnedMat;
				for (;;) {
					PendingJob job;
					{
						std::unique_lock lock(mutex_);
						wake_.wait(lock, [this] { return !jobs_.empty(); });
						job = std::move(jobs_.front());
						jobs_.pop_front();
					}
					if (job.req.isLive && !job.req.isLive())
						continue;

					const auto t0 = Clock::now();
					CloneResult res;
					std::vector<RE::NiSourceTexturePtr> prewarmed;
					res.node = LoadCopy(job.req.model, res.orderedNodes);
					if (res.node && job.req.base) {
						if (job.req.applyDirectionalMaterial) {
							res.material = ApplyDirectionalMaterial(*res.node, job.req.base);
							if ((res.material == DirectionalMaterial::kMultipass || res.material == DirectionalMaterial::kNoShape) &&
								warnedMat.insert(job.req.base->GetFormID()).second) {
								logger::warn("loader: base {:08X} ({}): {} (copy drawn without it)", job.req.base->GetFormID(), job.req.model,
									res.material == DirectionalMaterial::kMultipass ? "multipass directional material not applied" : "no shape takes its directional material");
							}
						}
						if (job.req.applyTextureSwaps && (!job.req.isLive || job.req.isLive()))
							PrewarmTextureSwaps(job.req.base, prewarmed);
					}
					res.loadMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

					if (job.req.isLive && !job.req.isLive())
						continue;  // target vanished while loading: drop without bothering the main thread

					std::lock_guard lock(mutex_);
					CompletedJob done{ std::move(res), std::move(job.req.model), job.req.base, job.req.applyTextureSwaps, std::move(prewarmed), std::move(job.req.isLive), std::move(job.onReady) };
					if (job.req.priority)
						ready_.push_front(std::move(done));
					else
						ready_.push_back(std::move(done));
				}
			}

			std::atomic<bool> installed_{ false };
			std::atomic<bool> failed_{ false };
			bool started_ = false;  // main thread only

			std::mutex mutex_;
			std::deque<PendingJob> jobs_;
			std::deque<CompletedJob> ready_;
			std::condition_variable wake_;

			std::mutex detachMutex_;
			std::deque<RE::NiPointer<RE::NiNode>> detaches_;
		};

		Loader& Singleton()
		{
			static auto* loader = new Loader();  // lives until process exit (detached loader thread)
			return *loader;
		}
	}

	RE::FormID ResolveFormId(std::string_view a_plugin, std::uint32_t a_local)
	{
		auto* dh = RE::TESDataHandler::GetSingleton();
		if (!dh)
			return 0;
		const auto* file = dh->LookupModByName(a_plugin);
		if (!file || (file->IsLight() ? file->GetSmallFileCompileIndex() : file->GetCompileIndex()) == 0xFF)
			return 0;
		return file->IsLight() ? (file->GetPartialIndex() << 12) | (a_local & 0xFFF) : (file->GetPartialIndex() << 24) | (a_local & 0xFFFFFF);
	}

	std::optional<std::uint32_t> ParseHex(std::string_view a_text)
	{
		std::uint32_t v = 0;
		const auto [end, ec] = std::from_chars(a_text.data(), a_text.data() + a_text.size(), v, 16);
		return ec == std::errc{} && end == a_text.data() + a_text.size() ? std::optional(v) : std::nullopt;
	}

	bool ShouldCullCopyForRef(RE::FormID a_ref)
	{
		auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_ref);
		if (!ref)
			return false;
		if (ref->IsDisabled())
			return true;  // disabled in worldstate: never show a copy in place of it
		if (!ref->Is3DLoaded())
			return false;
		auto* cell = ref->GetParentCell();
		if (!cell || !cell->IsAttached())
			return false;
		auto* root = ref->Get3D();
		auto* fade = root ? root->AsFadeNode() : nullptr;
		return !fade || fade->GetRuntimeData().currentFade >= 1.0f;
	}

	std::size_t ApplyTextureSwaps(RE::NiAVObject& a_copy, const RE::TESBoundObject* a_base)
	{
		if (!a_base)
			return 0;
		auto* model = skyrim_cast<RE::TESModel*>(const_cast<RE::TESBoundObject*>(a_base));
		auto* swap = model ? model->GetAsModelTextureSwap() : nullptr;
		if (!swap || !swap->alternateTextures || swap->numAlternateTextures == 0)
			return 0;

		// Count geometries in the same preorder traversal as Skyrim's TESModelTextureSwap::Apply
		// (1.6.1170 sub_1401E8A20) and pre-validate entries so a corrupt ESP with a null textureSet
		// or a shader property with a null material cannot crash inside the engine function.
		std::vector<RE::BSGeometry*> geoms;
		RE::BSVisit::TraverseScenegraphGeometries(&a_copy, [&](RE::BSGeometry* a_geo) {
			if (a_geo)
				geoms.push_back(a_geo);
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		if (geoms.empty())
			return 0;

		std::size_t matched = 0;
		for (std::uint32_t i = 0; i < swap->numAlternateTextures; ++i) {
			const auto& alt = swap->alternateTextures[i];
			if (alt.index3D == static_cast<std::uint32_t>(-1))
				continue;
			if (!alt.textureSet)
				return 0;  // sub_1401E8A20 calls BGSTextureSet::CreateBSShaderTextureSet without null-checking
			if (alt.index3D < geoms.size()) {
				auto* sp = geoms[alt.index3D]->GetGeometryRuntimeData().shaderProperty.get();
				if (sp && (netimmerse_cast<RE::BSLightingShaderProperty*>(sp) || netimmerse_cast<RE::BSGrassShaderProperty*>(sp)) && !sp->material)
					return 0;
				++matched;
			}
		}
		if (matched == 0)
			return 0;

		// TESModelTextureSwap::Apply (1.6.1170 sub_1401E8140, REL::ID 14837):
		// Calls BGSTextureSet::CreateBSShaderTextureSet (ID 21361), clones shared materials via
		// SetMaterial(mat, true), assigns textureSet, calls ClearTextures() + LoadTextureSet(0)
		// (ID 106510 — required for both vanilla OnLoadTextureSet and Community Shaders TruePBR),
		// handles NullTextureSet culling (kAppCulled), and runs SetupGeometry + FinishSetupGeometry.
		static REL::Relocation<void (*)(RE::TESModelTextureSwap*, RE::NiAVObject*)> apply{ REL::RelocationID(14660, 14837) };
		apply(swap, &a_copy);
		return matched;
	}

	std::size_t StartCloneAnimations(RE::NiAVObject* a_root, bool a_stripParticles)
	{
		if (!a_root)
			return 0;
		RE::NiTimeController::StartAnimations(a_root);

		auto scoreSequence = [](const RE::NiControllerSequence* a_seq, std::size_t a_total) -> int {
			if (!a_seq)
				return -1;
			std::string name = a_seq->name.c_str() ? a_seq->name.c_str() : "";
			for (auto& c : name)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			if (name == "animidle" || name == "idle" || name == "spin" || name == "loop")
				return 4;
			if (name.find("idle") != std::string::npos || name.find("spin") != std::string::npos || name.find("loop") != std::string::npos)
				return 3;
			if (a_seq->cycleType == RE::NiTimeController::CycleType::kLoop)
				return 2;
			return a_total == 1 ? 1 : -1;
		};

		auto isWaterfallCloudParticle = [](const RE::NiAVObject* a_obj) -> bool {
			const char* n = a_obj->name.c_str();
			return n && _strnicmp(n, "PCloud", 6) == 0;
		};

		// Bit 18 (0x40000): BSGeometry::UpdatePropertiesControllers (1.6.1170 sub_140D37D50)
		// gates shaderProperty/alphaProperty controller updates on this flag.
		constexpr auto kHasPropertyControllers = static_cast<RE::NiAVObject::Flag>(1u << 18);

		std::size_t activated = 0;
		RE::BSVisit::TraverseScenegraphObjects(a_root, [&](RE::NiAVObject* a_obj) {
			if (netimmerse_cast<RE::NiParticleSystem*>(a_obj) && (a_stripParticles || isWaterfallCloudParticle(a_obj))) {
				for (auto* c = a_obj->GetControllers(); c; c = c->GetNext())
					c->Stop();
				a_obj->SetAppCulled(true);
				return RE::BSVisit::BSVisitControl::kContinue;
			}

			// NiMultiTargetTransformController::Update (1.6.1170 sub_140D98C60) requires bit 1
			// (kSelectiveUpdate) on every target node before writing animated transforms.
			a_obj->GetFlags().set(
				RE::NiAVObject::Flag::kSelectiveUpdate,
				RE::NiAVObject::Flag::kSelectiveUpdateTransforms,
				RE::NiAVObject::Flag::kSelectiveUpdateController);

			if (auto* geo = a_obj->AsGeometry()) {
				const auto& rd = geo->GetGeometryRuntimeData();
				const bool hasPropCtlr =
					(rd.shaderProperty && rd.shaderProperty->GetControllers()) ||
					(rd.alphaProperty && rd.alphaProperty->GetControllers());
				if (hasPropCtlr)
					geo->GetFlags().set(kHasPropertyControllers);
			}

			for (auto* c = a_obj->GetControllers(); c; c = c->GetNext()) {
				auto* mgr = c->AsNiControllerManager();
				if (!mgr)
					continue;
				mgr->flags.set(RE::NiTimeController::Flag::kActive);
				if (!mgr->activeSequences.empty() || mgr->sequenceArray.empty())
					continue;
				RE::NiControllerSequence* best = nullptr;
				int bestScore = 0;
				const std::size_t n = mgr->sequenceArray.size();
				for (std::uint16_t i = 0; i < mgr->sequenceArray.size(); ++i) {
					auto* seq = mgr->sequenceArray[i].get();
					const int sc = scoreSequence(seq, n);
					if (sc > bestScore) {
						bestScore = sc;
						best = seq;
					}
				}
				if (best && best->Activate(0, true, 1.0f, 0.0f, nullptr, false))
					++activated;
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		return activated;
	}

	void StartCloneLoader()
	{
		Singleton().EnsureInstalled();
	}

	bool CloneLoaderFailed()
	{
		return Singleton().Failed();
	}

	void QueueCloneLoad(CloneRequest a_req, std::function<void(CloneResult)> a_onReady)
	{
		Singleton().EnsureInstalled();
		Singleton().Enqueue(std::move(a_req), std::move(a_onReady));
	}

	void QueueDetach(RE::NiPointer<RE::NiNode> a_node)
	{
		Singleton().EnqueueDetach(std::move(a_node));
	}

	std::size_t RegisterWaterShapes(RE::NiAVObject& a_root, RE::FormID a_baseId, RE::TESWorldSpace* a_world)
	{
		auto* ws = RE::TESWaterSystem::GetSingleton();
		if (!ws)
			return 0;

		std::vector<RE::BSGeometry*> waterGeos;
		RE::BSVisit::TraverseScenegraphGeometries(&a_root, [&](RE::BSGeometry* a_geo) {
			if (a_geo && netimmerse_cast<RE::BSWaterShaderProperty*>(a_geo->GetGeometryRuntimeData().shaderProperty.get()))
				waterGeos.push_back(a_geo);
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		if (waterGeos.empty())
			return 0;

		RE::TESWaterForm* waterForm = nullptr;
		if (auto* base = RE::TESForm::LookupByID<RE::TESBoundObject>(a_baseId)) {
			if (auto* acti = base->As<RE::TESObjectACTI>())
				waterForm = acti->waterForm;
			if (!waterForm)
				waterForm = base->GetWaterType();
		}
		if (!waterForm && a_world)
			waterForm = a_world->worldWater ? a_world->worldWater : a_world->lodWater;
		if (!waterForm)
			waterForm = RE::TESForm::LookupByID<RE::TESWaterForm>(0x18);  // DefaultWater
		if (!waterForm)
			return 0;

		for (auto* geo : waterGeos)
			ws->AddWater(geo, waterForm, std::numeric_limits<float>::max(), nullptr, true, false);
		return waterGeos.size();
	}

	void UnregisterWaterShapes(RE::NiAVObject& a_root)
	{
		auto* ws = RE::TESWaterSystem::GetSingleton();
		if (!ws)
			return;
		RE::BSVisit::TraverseScenegraphGeometries(&a_root, [&](RE::BSGeometry* a_geo) {
			if (a_geo && netimmerse_cast<RE::BSWaterShaderProperty*>(a_geo->GetGeometryRuntimeData().shaderProperty.get()))
				ws->RemoveWater(a_geo);
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}

	std::size_t CloneLoaderQueued()
	{
		return Singleton().Queued();
	}
}
