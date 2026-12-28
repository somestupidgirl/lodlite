#include "lod/MidRing.h"

#include "engine/Frame.h"
#include "engine/LargeRefLod.h"
#include "lod/CloneLoader.h"
#include "lod/Season.h"
#include "util/GamePath.h"
#include "util/Profile.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::lod
{
	namespace
	{
		// First line of the list lodlite_cli writes (src/lod/MidRing.h, kRingListHeader).
		constexpr std::string_view kListHeader = "lodlite ring 1";
		constexpr auto kStatsEvery = std::chrono::seconds(1);
		constexpr auto kCullEvery = std::chrono::milliseconds(100);

		using Clock = std::chrono::steady_clock;

		std::uint64_t cellKey(std::int32_t x, std::int32_t y)
		{
			return (std::uint64_t{ static_cast<std::uint32_t>(x) } << 32) | static_cast<std::uint32_t>(y);
		}

		struct Entry
		{
			RE::FormID ref = 0;
			RE::FormID base = 0;
			RE::NiTransform at;
		};

		struct WorldList
		{
			bool read = false;
			std::string name;  // the list's: the world's editor ID, or "<world>.<SUFFIX>" (Season)
			std::unordered_map<std::uint64_t, std::vector<Entry>> cells;
		};

		WorldList readList(std::string_view world)
		{
			WorldList list;
			list.read = true;
			const std::string path = std::format("Data\\lodlite\\{}.ring", world);
			std::ifstream in(lodlite::util::GamePath(path));
			std::string line;
			if (!in || !std::getline(in, line)) {
				logger::info("ring: no list for {} (engine large refs there)", world);
				return list;
			}
			if (line.ends_with('\r'))
				line.pop_back();
			if (line != kListHeader) {
				logger::warn("ring: {} starts with \"{}\", expected \"{}\" (built by another lodlite version): engine large refs in {}", path, line, kListHeader, world);
				return list;
			}
			std::size_t refs = 0, unresolved = 0;
			while (std::getline(in, line)) {
				std::istringstream s(line);
				std::string refPlugin, refLocal, basePlugin, baseLocal;
				std::int32_t x = 0, y = 0;
				if (!std::getline(s, refPlugin, '\t') || !std::getline(s, refLocal, '\t') || !std::getline(s, basePlugin, '\t') || !std::getline(s, baseLocal, '\t'))
					continue;
				Entry e;
				float scale = 1.0f;
				if (!(s >> x >> y >> e.at.translate.x >> e.at.translate.y >> e.at.translate.z))
					continue;
				for (auto& row : e.at.rotate.entry)
					for (auto& v : row)
						s >> v;
				if (!(s >> scale))
					continue;
				e.at.scale = scale;
				const auto refId = ParseHex(refLocal), baseId = ParseHex(baseLocal);
				if (!refId || !baseId)
					continue;
				e.ref = ResolveFormId(refPlugin, *refId);
				e.base = ResolveFormId(basePlugin, *baseId);
				if (!e.ref || !e.base || !RE::TESForm::LookupByID<RE::TESBoundObject>(e.base)) {
					++unresolved;
					continue;
				}
				list.cells[cellKey(x, y)].push_back(e);
				++refs;
			}
			logger::info("ring: {} refs in {} cells listed for {}{}", refs, list.cells.size(), world,
				unresolved ? std::format(" ({} entries whose plugin or base object is not loaded left out)", unresolved) : "");
			return list;
		}

		class Ring final : public engine::LargeRefListener
		{
		public:
			Ring()
			{
				StartCloneLoader();
				engine::AddFrameCallback([this] { Tick(); });
			}

			bool CellEntering(RE::TESWorldSpace* a_world, std::int32_t a_x, std::int32_t a_y) override
			{
				prof::Scope profScope(prof::Bucket::kRingEnter);
				enterThread_.Check();
				std::lock_guard state(stateMutex_);
				const auto key = cellKey(a_x, a_y);
				if (const auto in = cells_.find(key); in != cells_.end() && in->second.world == a_world) {
					in->second.hidden = false;  // already in (its engine list stays emptied): hidden again by the next tick
					return true;
				}
				if (CloneLoaderFailed())
					return false;  // nothing would load: engine large refs
				const auto list = ListOf(a_world);
				if (list->cells.empty())
					return false;  // no ring for this world: engine large refs
				// Cells of another world that never left (no clear-all ran): queue their copies for FramePoint detach.
				std::erase_if(cells_, [&](auto& c) {
					if (c.second.world == a_world)
						return false;
					DeferDetach(c.second);
					return true;
				});
				auto& cell = cells_[key];
				cell = {};
				cell.world = a_world;
				cell.x = a_x;
				cell.y = a_y;
				cell.generation = ++generation_;
				cell.started = Clock::now();
				cell.list = list;  // entries point into it: kept while the cell is in, whatever the season does to lists_
				const auto it = list->cells.find(key);
				if (it == list->cells.end())
					return true;  // nothing listed: nothing to hide either
				cell.entries = &it->second;
				cell.nodes.resize(it->second.size());
				cell.pending = it->second.size();
				const std::uint32_t gen = cell.generation;
				for (std::size_t i = 0; i < it->second.size(); ++i) {
					auto* base = RE::TESForm::LookupByID<RE::TESBoundObject>(it->second[i].base);
					auto* model = base ? skyrim_cast<RE::TESModel*>(base) : nullptr;
					const char* path = model ? model->GetModel() : nullptr;
					if (!path || !*path) {
						++cell.failed;
						--cell.pending;
						if (noModel_.insert(it->second[i].base).second)
							logger::warn("ring: {},{}: base {:08X} has no model (logged once per base)", a_x, a_y, it->second[i].base);
						continue;
					}
					CloneRequest req;
					req.model = path;
					req.base = base;
					req.applyTextureSwaps = true;
					req.applyDirectionalMaterial = true;
					req.isLive = [this, key, gen] { return Live(key, gen); };
					QueueCloneLoad(std::move(req), [this, key, gen, i, modelPath = std::string(path)](CloneResult res) {
						OnCloneReady(key, gen, i, modelPath, std::move(res));
					});
				}
				return true;
			}

			void CellLeft(RE::TESWorldSpace* a_world, std::int32_t a_x, std::int32_t a_y) override
			{
				prof::Scope profScope(prof::Bucket::kRingLeave);
				leaveThread_.Check();
				std::lock_guard state(stateMutex_);
				const auto it = cells_.find(cellKey(a_x, a_y));
				if (it == cells_.end() || it->second.world != a_world)
					return;
				DeferDetach(it->second);
				cells_.erase(it);  // its queued jobs are skipped via Live()
			}

			void SetMapOpen(bool a_open)
			{
				mapOpen_ = a_open;
				if (root_)
					root_->SetAppCulled(a_open);
			}

		private:
			struct Cell
			{
				RE::TESWorldSpace* world = nullptr;
				std::int32_t x = 0, y = 0;
				std::uint32_t generation = 0;
				std::shared_ptr<const WorldList> list;  // the list entries point into (a change of season replaces lists_' one)
				const std::vector<Entry>* entries = nullptr;
				std::vector<RE::NiPointer<RE::NiNode>> nodes;
				std::size_t pending = 0, failed = 0;
				bool hidden = false;
				bool logged = false;
				Clock::time_point started;
			};

			// Queues all copies of a cell for main-thread FramePoint detach (never mutates scene graph under locks).
			static void DeferDetach(Cell& a_cell)
			{
				for (auto& n : a_cell.nodes)
					if (n)
						QueueDetach(std::move(n));
			}

			// Logs each thread a callback runs on, once.
			class ThreadLog
			{
			public:
				explicit ThreadLog(const char* a_what) :
					what_(a_what) {}

				void Check()
				{
					const auto id = std::this_thread::get_id();
					std::lock_guard lock(mutex_);
					if (std::ranges::find(seen_, id) != seen_.end())
						return;
					seen_.push_back(id);
					logger::info("ring: {} ({} thread; the thread id is the log line's)", what_, seen_.size() == 1 ? "first" : "another");
				}

			private:
				const char* what_;
				std::mutex mutex_;
				std::vector<std::thread::id> seen_;
			};

			bool Live(std::uint64_t a_cell, std::uint32_t a_gen)
			{
				std::lock_guard state(stateMutex_);
				const auto it = cells_.find(a_cell);
				return it != cells_.end() && it->second.generation == a_gen;
			}

			// The world's list in the current season (Seasons of Skyrim: SeasonalListName), read again
			// when the season changes. Cells already in the grid keep their copies until they leave it.
			// A new list replaces the old one here only: cells already in hold the old one (Cell::list),
			// so their entries stay valid until they leave.
			std::shared_ptr<const WorldList> ListOf(RE::TESWorldSpace* a_world)
			{
				const char* id = a_world->GetFormEditorID();
				const std::string name = SeasonalListName(id && *id ? std::string(id) : std::format("{:08X}", a_world->GetFormID()), "ring");
				auto& list = lists_[a_world];
				if (!list || list->name != name) {
					auto fresh = std::make_shared<WorldList>(readList(name));
					fresh->name = name;
					list = std::move(fresh);
				}
				return list;
			}

			// The node our copies hang under, below the object root (where loaded cells attach).
			// Placed at child slot 3 (Skyrim's exterior cell static slot) because the exterior cull
			// dispatcher (1.6.1170 sub_14064BC20) skips slots 0, 1, and 4 (and special-cases 2 and 6)
			// of every ObjectLODRoot child at index >= 2.
			RE::NiNode* Root()
			{
				// Wait until the player is in an exterior worldspace (after persistentCell has
				// attached to TES::objRoot slot 2) instead of attaching on Frame 1 at the main menu.
				auto* player = RE::PlayerCharacter::GetSingleton();
				if (!player || !player->GetWorldspace())
					return nullptr;
				auto* tes = RE::TES::GetSingleton();
				RE::NiNode* objRoot = tes ? tes->objRoot : nullptr;
				// Slots 0 (BSTempNodeManager), 1 (TESWaterSystem), and 2 (persistentCell) must stay intact.
				if (!objRoot || objRoot->GetChildren().size() < 3)
					return nullptr;
				if (!root_) {
					root_.reset(RE::NiNode::Create(4));
					root_->name = "lodlite mid ring";
					modelsRoot_.reset(RE::NiNode::Create(0));
					modelsRoot_->name = "lodlite mid ring static";
					root_->SetAt(3, modelsRoot_.get());
				}
				if (root_->parent != objRoot) {
					root_->SetAppCulled(mapOpen_);
					objRoot->AttachChild(root_.get(), false);
					RE::NiUpdateData update{};
					root_->Update(update);
					logger::info("ring: root attached under the object root");
				} else if (root_->GetAppCulled() != mapOpen_) {
					root_->SetAppCulled(mapOpen_);
				}
				return modelsRoot_.get();
			}

			// Runs on the main thread inside FramePoint (budgeted by CloneLoader).
			void OnCloneReady(std::uint64_t a_cell, std::uint32_t a_gen, std::size_t a_index, const std::string& a_model, CloneResult a_res)
			{
				const auto t0 = Clock::now();
				++stats_.models;
				if (a_res.material == DirectionalMaterial::kApplied)
					++stats_.materials;
				if (a_res.swappedShapes > 0)
					++stats_.swaps;
				stats_.loadMs += a_res.loadMs;
				stats_.longestLoadMs = std::max(stats_.longestLoadMs, a_res.loadMs);

				RE::NiNode* root = Root();
				std::lock_guard state(stateMutex_);
				const auto it = cells_.find(a_cell);
				if (it == cells_.end() || it->second.generation != a_gen)
					return;  // the cell left meanwhile
				auto& cell = it->second;
				--cell.pending;
				if (!a_res.node || !root) {
					++cell.failed;
					if (unloadable_.insert(a_model).second)
						logger::warn("ring: {},{}: cannot load meshes\\{} (LOD stays drawn in cells using it; logged once per model)", cell.x, cell.y, a_model);
					return;
				}
				const auto& entry = (*cell.entries)[a_index];
				{
					prof::Scope attScope(prof::Bucket::kAttach);
					a_res.node->local = root->world.Invert() * entry.at;
					a_res.node->SetAppCulled(ShouldCullCopyForRef(entry.ref));
					root->AttachChild(a_res.node.get(), true);
					RE::NiUpdateData update{};
					a_res.node->UpdateDownwardPass(update, 0);
					if (prof::Enabled())
						prof::NoteSlowest("ringAttach", a_model, attScope.ElapsedMs());
				}
				{
					prof::Scope waterScope(prof::Bucket::kWaterReg, 0);
					if (RegisterWaterShapes(*a_res.node, entry.base, cell.world) > 0) {
						waterScope.SetCount(1);
						if (prof::Enabled())
							prof::NoteSlowest("ringWater", a_model, waterScope.ElapsedMs());
					}
				}
				cell.nodes[a_index] = std::move(a_res.node);
				stats_.longestAttachMs = std::max(stats_.longestAttachMs, std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
			}

			// Main thread after rendering: periodically cull copies whose real ref is drawn/disabled,
			// hide the -LargeRef LOD of cells whose copies are all in, and log per-second loader stats.
			void Tick()
			{
				prof::Scope profScope(prof::Bucket::kRingTick, 0);
				tickThread_.Check();
				const auto now = Clock::now();
				if (stats_.models && now - stats_.since >= kStatsEvery) {
					logger::info("ring: {} models loaded ({} directional, {} MODS swaps) in {:.0f} ms on loader thread over {:.1f} s (longest {:.0f} ms), attach longest {:.2f} ms, {} queued",
						stats_.models, stats_.materials, stats_.swaps, stats_.loadMs,
						std::chrono::duration<double>(now - stats_.since).count(), stats_.longestLoadMs, stats_.longestAttachMs, CloneLoaderQueued());
					stats_ = { now };
				} else if (!stats_.models) {
					stats_.since = now;
				}

				if (!Root())
					return;

				if (auto* ui = RE::UI::GetSingleton()) {
					const bool open = ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
					if (open != mapOpen_)
						SetMapOpen(open);
				}

				const bool doCull = (now - lastCull_) >= kCullEvery;
				if (doCull)
					lastCull_ = now;

				struct Hide
				{
					RE::TESWorldSpace* world;
					std::uint64_t key;
					std::uint32_t generation;
					std::int32_t x, y;
					bool listed;
					bool log;
					std::size_t models;
					std::size_t failed;
					double ms;
				};
				std::vector<Hide> hides;
				{
					std::lock_guard state(stateMutex_);
					for (auto& [key, cell] : cells_) {
						if (doCull && cell.entries) {
							for (std::size_t i = 0; i < cell.nodes.size(); ++i)
								if (auto& n = cell.nodes[i])
									n->SetAppCulled(ShouldCullCopyForRef((*cell.entries)[i].ref));
						}
						// Hide once all queued refs for the cell have resolved even if some failed
						// to load: keeping countdowns[cell] at {kUnset, 1} would permanently lock
						// the cell's -LargeRef LOD over the real loaded cell inside uGrids.
						if (!cell.hidden && cell.pending == 0)
							hides.push_back({ cell.world, key, cell.generation, cell.x, cell.y, cell.entries != nullptr, !cell.logged, cell.nodes.size(), cell.failed,
								std::chrono::duration<double, std::milli>(now - cell.started).count() });
					}
				}
				// Never wait on the engine's large-ref spinlock while stateMutex_ is held.
				for (auto& h : hides) {
					if (!engine::HideCellLargeRefLod(h.world, h.x, h.y))
						continue;
					{
						std::lock_guard again(stateMutex_);
						if (auto it = cells_.find(h.key); it != cells_.end() && it->second.generation == h.generation) {
							it->second.hidden = true;
							it->second.logged = true;
						}
					}
					if (h.listed && h.log) {
						if (h.failed)
							logger::info("ring: {},{} {} models in ({} failed, {:.0f} ms), LOD hidden", h.x, h.y, h.models, h.failed, h.ms);
						else
							logger::info("ring: {},{} {} models in ({:.0f} ms), LOD hidden", h.x, h.y, h.models, h.ms);
					}
				}
			}

			std::mutex stateMutex_;
			std::unordered_map<RE::TESWorldSpace*, std::shared_ptr<const WorldList>> lists_;
			std::unordered_map<std::uint64_t, Cell> cells_;  // cells of the grid this ring took
			std::uint32_t generation_ = 0;
			RE::NiPointer<RE::NiNode> root_, modelsRoot_;  // main thread only
			Clock::time_point lastCull_{};    // main thread only
			bool mapOpen_ = false;            // main thread only
			struct Stats
			{
				Clock::time_point since;
				std::size_t models = 0, materials = 0, swaps = 0;
				double loadMs = 0, longestLoadMs = 0, longestAttachMs = 0;
			} stats_;  // main thread only
			std::unordered_set<RE::FormID> noModel_;      // under stateMutex_: warned bases
			std::unordered_set<std::string> unloadable_;  // under stateMutex_: warned models
			ThreadLog enterThread_{ "cell entering" }, leaveThread_{ "cell left" }, tickThread_{ "tick" };
		};
		Ring* s_ring = nullptr;
	}

	engine::LargeRefListener* MidRingListener()
	{
		// Never destroyed: callbacks stay registered until the process exits.
		if (!s_ring)
			s_ring = new Ring();
		return s_ring;
	}

	void SetMidRingMapOpen(bool a_open)
	{
		if (s_ring)
			s_ring->SetMapOpen(a_open);
	}
}
