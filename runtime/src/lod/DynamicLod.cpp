#include "lod/DynamicLod.h"

#include "engine/Frame.h"
#include "lod/CloneLoader.h"
#include "lod/Season.h"
#include "util/GamePath.h"
#include "util/Profile.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::lod
{
	namespace
	{
		// Must match src/lod/DynamicLod.h.
		constexpr std::string_view kListHeader = "lodlite dynamic 1";
		constexpr float kCellSize = 4096.0f;
		constexpr float kUnloadHysteresis = 2048.0f;
		constexpr auto kEvalEvery = std::chrono::milliseconds(200);
		constexpr auto kStatsEvery = std::chrono::seconds(5);

		namespace Flag
		{
			constexpr std::uint32_t kSwitchable = 1u << 0;
			constexpr std::uint32_t kParentOpposite = 1u << 1;
			constexpr std::uint32_t kAnimated = 1u << 2;
			constexpr std::uint32_t kNightGlow = 1u << 3;
			constexpr std::uint32_t kChildWorld = 1u << 4;
			constexpr std::uint32_t kUseBaseSwaps = 1u << 5;
			constexpr std::uint32_t kStartsDisabled = 1u << 6;
		}

		using Clock = std::chrono::steady_clock;

		std::uint64_t cellKey(std::int32_t x, std::int32_t y)
		{
			return (std::uint64_t{ static_cast<std::uint32_t>(x) } << 32) | static_cast<std::uint32_t>(y);
		}

		struct Config
		{
			bool enabled = true;
			float distanceScale = 1.0f;
			float nightStart = 19.0f;
			float nightEnd = 6.0f;
			std::size_t maxActive = 1000;
			// Skyrim's BSBatchRenderer::CreateGeometryGroup uses an unguarded 512-entry static
			// array for BSOrderedNode alpha groups. Cap concurrent visible BSOrderedNode instances
			// from DynamicLod clones so dense waterfall/fire load orders cannot overflow 512.
			std::uint32_t maxOrderedNodes = 400;
		};

		std::string trim(std::string_view s)
		{
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
				s.remove_prefix(1);
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
				s.remove_suffix(1);
			return std::string(s);
		}

		std::string lowerAscii(std::string_view s)
		{
			std::string r(s);
			for (auto& c : r)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return r;
		}

		Config loadConfig()
		{
			Config cfg;
			std::ifstream in(lodlite::util::GamePath("Data\\SKSE\\Plugins\\lodlite.ini"));
			if (!in)
				return cfg;
			std::string section, line;
			while (std::getline(in, line)) {
				if (const auto semi = line.find(';'); semi != std::string::npos)
					line.resize(semi);
				if (const auto hash = line.find('#'); hash != std::string::npos)
					line.resize(hash);
				const std::string t = trim(line);
				if (t.empty())
					continue;
				if (t.front() == '[' && t.back() == ']') {
					section = lowerAscii(trim(std::string_view(t).substr(1, t.size() - 2)));
					continue;
				}
				const auto eq = t.find('=');
				if (eq == std::string::npos || section != "dynamic")
					continue;
				const std::string k = lowerAscii(trim(std::string_view(t).substr(0, eq)));
				const std::string v = lowerAscii(trim(std::string_view(t).substr(eq + 1)));
				try {
					if (k == "benabled")
						cfg.enabled = (v == "1" || v == "true" || v == "yes");
					else if (k == "fdistancescale")
						cfg.distanceScale = std::clamp(std::stof(v), 0.1f, 4.0f);
					else if (k == "fnightstart")
						cfg.nightStart = std::clamp(std::stof(v), 0.0f, 24.0f);
					else if (k == "fnightend")
						cfg.nightEnd = std::clamp(std::stof(v), 0.0f, 24.0f);
					else if (k == "imaxactive")
						cfg.maxActive = static_cast<std::size_t>(std::clamp(std::stoi(v), 32, 4096));
					else if (k == "imaxorderednodes")
						cfg.maxOrderedNodes = static_cast<std::uint32_t>(std::clamp(std::stoi(v), 32, 400));
				} catch (...) {
				}
			}
			return cfg;
		}

		struct Entry
		{
			std::uint32_t id = 0;  // unique index within WorldData
			RE::FormID ref = 0;
			RE::FormID base = 0;
			RE::FormID parent = 0;
			std::uint32_t flags = 0;
			float maxDist = 40960.0f;
			std::string model;
			RE::NiTransform at;
		};

		struct WorldData
		{
			bool read = false;
			std::string name;  // the list's: the world's editor ID, or "<world>.<SUFFIX>" (Season)
			std::vector<Entry> all;
			std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;
			float maxEntryDist = 0.0f;
		};

		WorldData readWorld(std::string_view world)
		{
			WorldData wd;
			wd.read = true;
			const std::string path = std::format("Data\\lodlite\\{}.dynamic", world);
			std::ifstream in(lodlite::util::GamePath(path));
			std::string line;
			if (!in || !std::getline(in, line)) {
				logger::info("dynamic: no list for {}", world);
				return wd;
			}
			if (line.ends_with('\r'))
				line.pop_back();
			if (line != kListHeader) {
				logger::warn("dynamic: {} starts with \"{}\", expected \"{}\": skipped", path, line, kListHeader);
				return wd;
			}
			std::size_t unresolved = 0;
			while (std::getline(in, line)) {
				if (line.ends_with('\r'))
					line.pop_back();
				std::istringstream s(line);
				std::string refPlugin, refLocal, basePlugin, baseLocal, parentPlugin, parentLocal, flagsStr, distStr, modelPath;
				if (!std::getline(s, refPlugin, '\t') || !std::getline(s, refLocal, '\t') ||
					!std::getline(s, basePlugin, '\t') || !std::getline(s, baseLocal, '\t') ||
					!std::getline(s, parentPlugin, '\t') || !std::getline(s, parentLocal, '\t') ||
					!std::getline(s, flagsStr, '\t') || !std::getline(s, distStr, '\t') ||
					!std::getline(s, modelPath, '\t'))
					continue;
				std::int32_t cx = 0, cy = 0;
				Entry e;
				float scale = 1.0f;
				if (!(s >> cx >> cy >> e.at.translate.x >> e.at.translate.y >> e.at.translate.z))
					continue;
				for (auto& row : e.at.rotate.entry)
					for (auto& v : row)
						s >> v;
				if (!(s >> scale))
					continue;
				e.at.scale = scale;

				const auto refHex = ParseHex(refLocal), baseHex = ParseHex(baseLocal);
				if (!refHex || !baseHex || modelPath.empty())
					continue;
				e.ref = ResolveFormId(refPlugin, *refHex);
				e.base = ResolveFormId(basePlugin, *baseHex);
				if (!e.ref || !e.base) {
					++unresolved;
					continue;
				}
				if (parentPlugin != "-") {
					if (const auto parentHex = ParseHex(parentLocal))
						e.parent = ResolveFormId(parentPlugin, *parentHex);
				}
				try {
					e.flags = static_cast<std::uint32_t>(std::stoul(flagsStr));
					e.maxDist = std::stof(distStr);
				} catch (...) {
					continue;
				}
				e.model = std::move(modelPath);
				e.id = static_cast<std::uint32_t>(wd.all.size());
				wd.maxEntryDist = std::max(wd.maxEntryDist, e.maxDist);
				wd.cells[cellKey(cx, cy)].push_back(e.id);
				wd.all.push_back(std::move(e));
			}
			logger::info("dynamic: {} entries in {} cells listed for {}{}", wd.all.size(), wd.cells.size(), world,
				unresolved ? std::format(" ({} unresolved entries skipped)", unresolved) : "");
			return wd;
		}

		// Evaluates whether an entry is enabled in the live game worldstate.
		// Persistent enable parents stay loaded in allForms across the entire worldspace, so checking
		// e.parent works accurately at any LOD distance.
		bool isWorldstateEnabled(const Entry& a_e)
		{
			if (!(a_e.flags & Flag::kSwitchable))
				return true;
			if (a_e.parent != 0) {
				if (auto* parent = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_e.parent)) {
					const bool parentEnabled = !parent->IsDisabled();
					return (a_e.flags & Flag::kParentOpposite) ? !parentEnabled : parentEnabled;
				}
			}
			if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_e.ref))
				return !ref->IsDisabled();
			return !(a_e.flags & Flag::kStartsDisabled);
		}

		bool isNightHour(float a_hour, const Config& a_cfg)
		{
			if (a_cfg.nightStart > a_cfg.nightEnd)
				return a_hour >= a_cfg.nightStart || a_hour < a_cfg.nightEnd;
			return a_hour >= a_cfg.nightStart && a_hour < a_cfg.nightEnd;
		}

		class DynamicManager
		{
		public:
			DynamicManager() :
				cfg_(loadConfig())
			{
				logger::info("dynamic: {} (distScale={:.2f}, night={:.1f}-{:.1f}, maxActive={}, maxOrdered={})",
					cfg_.enabled ? "enabled" : "disabled via lodlite.ini", cfg_.distanceScale, cfg_.nightStart, cfg_.nightEnd, cfg_.maxActive, cfg_.maxOrderedNodes);
				if (!cfg_.enabled)
					return;
				StartCloneLoader();
				engine::AddFrameCallback([this] { Tick(); });
			}

			void ForceReevaluate()
			{
				forceEval_.store(true, std::memory_order_release);
			}

			void SetMapOpen(bool a_open)
			{
				mapOpen_ = a_open;
				if (root_)
					root_->SetAppCulled(a_open);
			}

		private:
			struct ActiveEntry
			{
				RE::NiPointer<RE::NiNode> node;  // null while loading on CloneLoader
				bool loading = false;
				bool animated = false;
				std::uint32_t orderedNodes = 0;
			};

			// The world's list by the name Tick picked (currentList_).
			const WorldData& DataOf(RE::TESWorldSpace* a_world)
			{
				auto& wd = worlds_[a_world];
				if (!wd.read || wd.name != currentList_) {
					wd = readWorld(currentList_);
					wd.name = currentList_;
				}
				return wd;
			}

			// Creates/attaches our two branches under TES::objRoot ("ObjectLODRoot"):
			//   "lodlite dynamic" ->
			//     slot 3: "lodlite dynamic static" (switchable/glow/water nodes)
			//     slot 5: "lodlite dynamic anim"   (animated nodes)
			// Skyrim's exterior cull dispatcher (1.6.1170 sub_14064BC20) treats every child of
			// ObjectLODRoot at index >= 2 as a cell multi-bound container and skips child slots
			// 0, 1, and 4 (and special-cases slots 2 and 6). Placing our sub-roots at slots 3 and 5
			// (Skyrim's own exterior static/dynamic cell slots) ensures every child is enqueued.
			bool EnsureRoots()
			{
				auto* tes = RE::TES::GetSingleton();
				RE::NiNode* objRoot = tes ? tes->objRoot : nullptr;
				if (!objRoot)
					return false;
				if (!root_) {
					root_.reset(RE::NiNode::Create(6));
					root_->name = "lodlite dynamic";
					root_->GetFlags().set(
						RE::NiAVObject::Flag::kSelectiveUpdate,
						RE::NiAVObject::Flag::kSelectiveUpdateTransforms,
						RE::NiAVObject::Flag::kSelectiveUpdateController);

					staticRoot_.reset(RE::NiNode::Create(0));
					staticRoot_->name = "lodlite dynamic static";
					root_->SetAt(3, staticRoot_.get());

					animRoot_.reset(RE::NiNode::Create(0));
					animRoot_->name = "lodlite dynamic anim";
					animRoot_->GetFlags().set(
						RE::NiAVObject::Flag::kSelectiveUpdate,
						RE::NiAVObject::Flag::kSelectiveUpdateTransforms,
						RE::NiAVObject::Flag::kSelectiveUpdateController);
					root_->SetAt(5, animRoot_.get());
				}
				if (root_->parent != objRoot) {
					root_->SetAppCulled(mapOpen_);
					objRoot->AttachChild(root_.get(), false);
					RE::NiUpdateData update{};
					root_->Update(update);
					logger::info("dynamic: root attached under the object root");
				} else if (root_->GetAppCulled() != mapOpen_) {
					root_->SetAppCulled(mapOpen_);
				}
				return true;
			}

			void ClearActive()
			{
				generation_.fetch_add(1, std::memory_order_acq_rel);
				for (auto& [id, act] : active_) {
					if (act.node)
						QueueDetach(std::move(act.node));
				}
				active_.clear();
			}

			void OnCloneReady(std::uint32_t a_gen, std::uint32_t a_entryId, const std::string& a_model, CloneResult a_res)
			{
				if (a_gen != generation_.load(std::memory_order_acquire))
					return;  // world changed meanwhile
				const auto it = active_.find(a_entryId);
				if (it == active_.end() || !it->second.loading)
					return;
				it->second.loading = false;

				if (!a_res.node || !currentWorld_ || !EnsureRoots()) {
					active_.erase(it);
					if (!a_res.node && unloadable_.insert(a_model).second)
						logger::warn("dynamic: cannot load meshes\\{} (logged once per model)", a_model);
					return;
				}
				const auto& wd = DataOf(currentWorld_);
				if (a_entryId >= wd.all.size()) {
					active_.erase(it);
					return;
				}
				const Entry& e = wd.all[a_entryId];
				const bool anim = (e.flags & Flag::kAnimated) != 0;
				RE::NiNode* parentRoot = anim ? animRoot_.get() : staticRoot_.get();

				a_res.node->local = parentRoot->world.Invert() * e.at;
				bool want = ShouldDrawNow(e, lastNight_);
				if (want && a_res.orderedNodes > 0) {
					const std::uint32_t used = CurrentVisibleOrderedNodes();
					if (used + a_res.orderedNodes > cfg_.maxOrderedNodes)
						want = false;  // next 200ms eval decides priority cleanly without spiking past cap
				}
				a_res.node->SetAppCulled(!want);
				if (anim) {
					prof::Scope animScope(prof::Bucket::kAnimStart);
					const bool isWaterfall = lowerAscii(e.model).find("waterfall") != std::string::npos;
					sequencesActivated_ += StartCloneAnimations(a_res.node.get(), isWaterfall);
					if (prof::Enabled())
						prof::NoteSlowest("dynAnimStart", a_model, animScope.ElapsedMs());
				}
				{
					prof::Scope attScope(prof::Bucket::kAttach);
					parentRoot->AttachChild(a_res.node.get(), true);
					RE::NiUpdateData update{};
					if (anim) {
						update.time = animTime_;
						update.flags.set(RE::NiUpdateData::Flag::kDirty);
					}
					a_res.node->UpdateDownwardPass(update, 0);
					if (prof::Enabled())
						prof::NoteSlowest("dynAttach", a_model, attScope.ElapsedMs());
				}
				{
					prof::Scope waterScope(prof::Bucket::kWaterReg, 0);
					if (RegisterWaterShapes(*a_res.node, e.base, currentWorld_) > 0) {
						waterScope.SetCount(1);
						if (prof::Enabled())
							prof::NoteSlowest("dynWater", a_model, waterScope.ElapsedMs());
					}
				}
				it->second.node = std::move(a_res.node);
				it->second.animated = anim;
				it->second.orderedNodes = a_res.orderedNodes;
				++loadedTotal_;
			}

			static bool ShouldDrawNow(const Entry& a_e, bool a_isNight)
			{
				if ((a_e.flags & Flag::kNightGlow) && !a_isNight)
					return false;
				if (!isWorldstateEnabled(a_e))
					return false;
				// Child-world entries (e.g. Whiterun windmills/windows viewed from Tamriel) never
				// overlap a loaded Tamriel ref; own-world entries yield to their loaded real ref.
				if (!(a_e.flags & Flag::kChildWorld) && ShouldCullCopyForRef(a_e.ref))
					return false;
				return true;
			}

			static std::uint8_t PriorityTier(const Entry& a_e)
			{
				// Far landmarks (windmills, rotors, waterwheels, ships, major waterfalls, big quest structures)
				// always win slots over closer small clutter (campfires, banners).
				if (a_e.maxDist >= 60000.0f)
					return 0;
				if (a_e.flags & (Flag::kNightGlow | Flag::kSwitchable))
					return 1;
				return 2;
			}

			void TickAnimations()
			{
				if (!animRoot_ || active_.empty())
					return;
				auto* ui = RE::UI::GetSingleton();
				if (ui && ui->GameIsPaused())
					return;
				auto* timer = RE::BSTimer::GetSingleton();
				const float dt = timer ? timer->delta : 0.0f;
				if (dt <= 0.0f || dt >= 0.25f)
					return;
				prof::Scope animScope(prof::Bucket::kDynAnim, 0);
				animTime_ += dt;
				RE::NiUpdateData upd{};
				upd.time = animTime_;
				upd.flags.set(RE::NiUpdateData::Flag::kDirty);
				std::uint32_t updated = 0;
				for (auto& [id, act] : active_) {
					if (act.animated && act.node && !act.node->GetAppCulled()) {
						act.node->UpdateDownwardPass(upd, 0);
						++updated;
					}
				}
				animScope.SetCount(updated);
			}

			std::uint32_t CurrentVisibleOrderedNodes() const
			{
				std::uint32_t total = 0;
				for (const auto& [id, act] : active_) {
					if (act.orderedNodes > 0 && act.node && !act.node->GetAppCulled())
						total += act.orderedNodes;
				}
				return total;
			}

			void Tick()
			{
				if (!cfg_.enabled || CloneLoaderFailed())
					return;

				// Belt-and-suspenders sync with MapMenu state (MenuOpenCloseEvent hides root_
				// synchronously before frame 0 renders; this guarantees root_ never stays stuck).
				if (auto* ui = RE::UI::GetSingleton()) {
					const bool open = ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
					if (open != mapOpen_)
						SetMapOpen(open);
				}
				if (mapOpen_) {
					if (root_ && !root_->GetAppCulled())
						root_->SetAppCulled(true);
					return;
				}

				auto* player = RE::PlayerCharacter::GetSingleton();
				RE::TESWorldSpace* world = player ? player->GetWorldspace() : nullptr;

				if (world != currentWorld_) {
					ClearActive();
					currentWorld_ = world;
					currentList_.clear();
					lastEval_ = {};
					if (world)
						logger::info("dynamic: entered worldspace {}", world->GetFormEditorID() ? world->GetFormEditorID() : "(unnamed)");
				}
				if (!world || !player)
					return;

				// Advance animated dynamic LOD every frame (TES::objRoot does not tick NiTimeControllers on its own).
				TickAnimations();

				const auto now = Clock::now();
				const bool forced = forceEval_.exchange(false, std::memory_order_acq_rel);
				if (!forced && (now - lastEval_) < kEvalEvery)
					return;
				lastEval_ = now;
				prof::Scope evalScope(prof::Bucket::kDynEval);

				if (!EnsureRoots())
					return;

				// Seasons of Skyrim: the current season's list when it has its own. A change of season
				// starts over as a change of world does.
				{
					const char* id = world->GetFormEditorID();
					std::string list = SeasonalListName(id && *id ? std::string(id) : std::format("{:08X}", world->GetFormID()), "dynamic");
					if (list != currentList_) {
						if (!currentList_.empty()) {
							ClearActive();
							logger::info("dynamic: season changed: list {}", list);
						}
						currentList_ = std::move(list);
					}
				}
				const auto& wd = DataOf(world);
				if (wd.all.empty())
					return;

				const auto* cal = RE::Calendar::GetSingleton();
				const float hour = cal ? cal->GetHour() : 12.0f;
				lastNight_ = isNightHour(hour, cfg_);

				const auto pos = player->GetPosition();
				const std::int32_t pcx = static_cast<std::int32_t>(std::floor(pos.x / kCellSize));
				const std::int32_t pcy = static_cast<std::int32_t>(std::floor(pos.y / kCellSize));
				const std::int32_t radiusCells = std::clamp(
					static_cast<std::int32_t>(std::ceil((wd.maxEntryDist * cfg_.distanceScale + kUnloadHysteresis) / kCellSize)) + 1, 1, 24);

				// 1. Gather all eligible in-range entries (both active and not yet active) and keep the
				// top maxActive by (priority tier, distance), with a hysteresis bonus for already-active
				// entries so moving across the map cleanly evicts old far entries instead of starving new ones.
				struct Candidate
				{
					std::uint32_t id;
					std::uint8_t tier;
					float sortDist2;
					bool wasActive;
				};
				std::vector<Candidate> pool;
				pool.reserve(std::min<std::size_t>(wd.all.size(), cfg_.maxActive * 2));

				for (std::int32_t cy = pcy - radiusCells; cy <= pcy + radiusCells; ++cy) {
					for (std::int32_t cx = pcx - radiusCells; cx <= pcx + radiusCells; ++cx) {
						const auto cit = wd.cells.find(cellKey(cx, cy));
						if (cit == wd.cells.end())
							continue;
						for (std::uint32_t id : cit->second) {
							const Entry& e = wd.all[id];
							const bool isActive = active_.contains(id);
							const float dx = e.at.translate.x - pos.x;
							const float dy = e.at.translate.y - pos.y;
							const float d2 = dx * dx + dy * dy;
							const float r = e.maxDist * cfg_.distanceScale + (isActive ? kUnloadHysteresis : 0.0f);
							if (d2 > r * r)
								continue;
							if ((e.flags & Flag::kNightGlow) && !lastNight_)
								continue;
							if (!isWorldstateEnabled(e))
								continue;
							if (!isActive && unloadable_.contains(e.model))
								continue;
							// 15% distance hysteresis for already-active entries to prevent cap-edge thrashing.
							pool.push_back({ id, PriorityTier(e), isActive ? d2 * 0.72f : d2, isActive });
						}
					}
				}

				auto cmp = [](const Candidate& a, const Candidate& b) {
					return a.tier != b.tier ? a.tier < b.tier : a.sortDist2 < b.sortDist2;
				};
				if (pool.size() > cfg_.maxActive) {
					std::ranges::nth_element(pool, pool.begin() + static_cast<std::ptrdiff_t>(cfg_.maxActive), cmp);
					pool.resize(cfg_.maxActive);
				}

				std::unordered_set<std::uint32_t> keep;
				keep.reserve(pool.size());
				for (const auto& c : pool)
					keep.insert(c.id);

				// 2. Evict active entries that left range, were disabled, or lost priority to closer/higher-tier entries.
				std::uint32_t wantedOrderedTotal = 0;
				std::size_t orderedCapped = 0;
				struct OrderedCand
				{
					ActiveEntry* act;
					std::uint8_t tier;
					float sortDist2;
				};
				std::vector<OrderedCand> orderedWanted;
				for (auto it = active_.begin(); it != active_.end();) {
					if (!keep.contains(it->first)) {
						if (it->second.node)
							QueueDetach(std::move(it->second.node));
						it = active_.erase(it);
						continue;
					}
					if (it->second.node) {
						const Entry& e = wd.all[it->first];
						const bool wasVisible = !it->second.node->GetAppCulled();
						const bool want = ShouldDrawNow(e, lastNight_);
						if (want && it->second.orderedNodes > 0) {
							wantedOrderedTotal += it->second.orderedNodes;
							const float dx = e.at.translate.x - pos.x;
							const float dy = e.at.translate.y - pos.y;
							const float d2 = dx * dx + dy * dy;
							orderedWanted.push_back({ &it->second, PriorityTier(e), wasVisible ? d2 * 0.85f : d2 });
						}
						it->second.node->SetAppCulled(!want);
					}
					++it;
				}
				if (wantedOrderedTotal > cfg_.maxOrderedNodes) {
					std::ranges::sort(orderedWanted, [](const OrderedCand& a, const OrderedCand& b) {
						return a.tier != b.tier ? a.tier < b.tier : a.sortDist2 < b.sortDist2;
					});
					std::uint32_t used = 0;
					for (auto& oc : orderedWanted) {
						if (used + oc.act->orderedNodes <= cfg_.maxOrderedNodes) {
							used += oc.act->orderedNodes;
						} else {
							oc.act->node->SetAppCulled(true);
							++orderedCapped;
						}
					}
				}

				// 3. Queue newly selected entries nearest/highest-priority first.
				std::vector<Candidate> toLoad;
				for (const auto& c : pool)
					if (!c.wasActive)
						toLoad.push_back(c);
				std::ranges::sort(toLoad, cmp);

				const std::uint32_t gen = generation_.load(std::memory_order_acquire);
				for (const auto& c : toLoad) {
					const Entry& e = wd.all[c.id];
					active_.emplace(c.id, ActiveEntry{ nullptr, true, (e.flags & Flag::kAnimated) != 0 });
					CloneRequest req;
					req.model = e.model;
					req.base = (e.flags & Flag::kUseBaseSwaps) ? RE::TESForm::LookupByID<RE::TESBoundObject>(e.base) : nullptr;
					req.applyTextureSwaps = (e.flags & Flag::kUseBaseSwaps) != 0;
					req.applyDirectionalMaterial = (e.flags & Flag::kUseBaseSwaps) != 0;
					req.isLive = [this, gen] { return generation_.load(std::memory_order_acquire) == gen; };
					QueueCloneLoad(std::move(req), [this, gen, id = c.id, modelPath = e.model](CloneResult res) {
						OnCloneReady(gen, id, modelPath, std::move(res));
					});
				}

				if (loadedTotal_ && (now - lastStats_) >= kStatsEvery) {
					std::size_t drawn = 0, animDrawn = 0;
					std::uint32_t orderedDrawn = 0;
					for (const auto& [id, act] : active_) {
						if (act.node && !act.node->GetAppCulled()) {
							++drawn;
							orderedDrawn += act.orderedNodes;
							if (act.animated)
								++animDrawn;
						}
					}
					logger::info("dynamic: {} active ({} visible, {} animated, {} ordered{}, {} seqs), {} total loaded, night={}",
						active_.size(), drawn, animDrawn, orderedDrawn,
						orderedCapped ? std::format(", {} capped", orderedCapped) : "",
						sequencesActivated_, loadedTotal_, lastNight_ ? "yes" : "no");
					lastStats_ = now;
				}
			}

			Config cfg_;
			std::unordered_map<RE::TESWorldSpace*, WorldData> worlds_;
			RE::TESWorldSpace* currentWorld_ = nullptr;
			std::string currentList_;  // the list of currentWorld_ in use (Season)
			std::unordered_map<std::uint32_t, ActiveEntry> active_;
			std::unordered_set<std::string> unloadable_;
			RE::NiPointer<RE::NiNode> root_, staticRoot_, animRoot_;
			std::atomic<std::uint32_t> generation_{ 0 };
			std::atomic<bool> forceEval_{ false };
			Clock::time_point lastEval_{};
			Clock::time_point lastStats_{};
			std::size_t loadedTotal_ = 0;
			std::size_t sequencesActivated_ = 0;
			float animTime_ = 0.0f;
			bool lastNight_ = false;
			bool mapOpen_ = false;
		};

		DynamicManager* s_manager = nullptr;
	}

	void InstallDynamicLod()
	{
		if (!s_manager)
			s_manager = new DynamicManager();
	}

	void NotifyDynamicLodSaveLoaded()
	{
		if (s_manager)
			s_manager->ForceReevaluate();
	}

	void SetDynamicLodMapOpen(bool a_open)
	{
		if (s_manager)
			s_manager->SetMapOpen(a_open);
	}
}
