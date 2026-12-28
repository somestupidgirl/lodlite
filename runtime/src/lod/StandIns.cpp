#include "lod/StandIns.h"

#include "engine/Frame.h"
#include "lod/CloneLoader.h"
#include "lod/Season.h"
#include "util/GamePath.h"
#include "util/Profile.h"

#include <cctype>
#include <chrono>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::lod
{
	namespace
	{
		constexpr float kCellSize = 4096.0f;
		// First line of the list lodlite_cli writes (src/lod/StandIns.h, kStandInListHeader).
		constexpr std::string_view kListHeader = "lodlite standins 1";

		std::string lower(std::string_view s)
		{
			std::string r(s);
			for (auto& c : r)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return r;
		}

		std::uint64_t cellKey(std::int32_t x, std::int32_t y)
		{
			return (std::uint64_t{ static_cast<std::uint32_t>(x) } << 32) | static_cast<std::uint32_t>(y);
		}

		// Cells with a stand-in per list (the world's editor ID, or "<world>.<SUFFIX>" in a season
		// that has its own: SeasonalListName), read when its first cell loads. Main thread only (cell tasks).
		class CellLists
		{
		public:
			bool has(std::string_view world, std::int32_t x, std::int32_t y)
			{
				const std::string key = lower(world);
				auto it = worlds_.find(key);
				if (it == worlds_.end())
					it = worlds_.emplace(key, read(world)).first;
				return it->second.contains(cellKey(x, y));
			}

		private:
			static std::unordered_set<std::uint64_t> read(std::string_view world)
			{
				std::unordered_set<std::uint64_t> cells;
				const std::string path = std::format("Data\\lodlite\\{}.standins", world);
				std::ifstream in(lodlite::util::GamePath(path));
				std::string header;
				if (!in || !std::getline(in, header)) {
					logger::info("stand-ins: no list for {}", world);
					return cells;
				}
				if (header.ends_with('\r'))
					header.pop_back();
				if (header != kListHeader) {
					logger::warn("stand-ins: {} starts with \"{}\", expected \"{}\" (built by another lodlite version): none for {}", path, header, kListHeader, world);
					return cells;
				}
				std::size_t bad = 0;
				for (std::string line; std::getline(in, line);) {
					std::istringstream s(line);
					std::int32_t x, y;
					if (s >> x >> y)
						cells.insert(cellKey(x, y));
					else if (line.find_first_not_of(" \t\r") != std::string::npos)
						++bad;
				}
				logger::info("stand-ins: {} cells listed for {}{}", cells.size(), world, bad ? std::format(" ({} unreadable lines skipped)", bad) : "");
				return cells;
			}

			std::unordered_map<std::string, std::unordered_set<std::uint64_t>> worlds_;
		};

		CellLists lists;
		std::unordered_set<RE::FormID> inflight;  // main thread only

		// lodlite_cli names the model's root this way (writeStandInModels).
		std::string nodeName(std::string_view world, std::int32_t x, std::int32_t y)
		{
			return std::format("lodlite standin {} {},{}", world, x, y);
		}

		bool attached(RE::NiNode& cell3D, const std::string& name)
		{
			for (auto& child : cell3D.GetChildren())
				if (child && _stricmp(child->name.c_str(), name.c_str()) == 0)
					return true;
			return false;
		}

		// A stand-in of this world and cell from another season (the season changed while the cell
		// stayed loaded): "lodlite standin <world> x,y" or "lodlite standin <world>.<SUFFIX> x,y".
		void detachOtherSeasons(RE::NiNode& cell3D, std::string_view world, const std::string& keep)
		{
			const std::string prefix = std::format("lodlite standin {}", world);
			std::vector<RE::NiAVObject*> gone;
			for (auto& child : cell3D.GetChildren()) {
				if (!child)
					continue;
				const std::string_view n = child->name.c_str();
				if (n.size() > prefix.size() && _strnicmp(n.data(), prefix.data(), prefix.size()) == 0 && (n[prefix.size()] == ' ' || n[prefix.size()] == '.') &&
					_stricmp(n.data(), keep.c_str()) != 0 && n.substr(n.rfind(' ')) == std::string_view(keep).substr(keep.rfind(' ')))
					gone.push_back(child.get());
			}
			for (auto* g : gone)
				cell3D.DetachChild(g);
		}

		void attach(RE::FormID cellId);

		// list: the season's or default list the model is from (SeasonalListName when it was queued).
		void finishAttach(RE::FormID cellId, const std::string& world, const std::string& list, std::int32_t cx, std::int32_t cy, const std::string& path, CloneResult res)
		{
			inflight.erase(cellId);
			if (!res.node) {
				logger::warn("stand-ins: cannot load meshes\\{}", path);
				return;
			}
			auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(cellId);
			if (!cell || !cell->IsExteriorCell() || !cell->IsAttached())
				return;
			auto& data = cell->GetRuntimeData();
			if (!data.worldSpace || cell == data.worldSpace->persistentCell)
				return;
			const auto* xy = cell->GetCoordinates();
			RE::NiNode* cell3D = data.loadedData ? data.loadedData->cell3D.get() : nullptr;
			if (!xy || xy->cellX != cx || xy->cellY != cy || !cell3D)
				return;
			if (SeasonalListName(world, "standins") != list) {  // the season changed while it loaded
				attach(cellId);
				return;
			}
			const std::string name = nodeName(list, cx, cy);
			if (attached(*cell3D, name))
				return;
			detachOtherSeasons(*cell3D, world, name);

			const auto t0 = std::chrono::steady_clock::now();
			prof::Scope attScope(prof::Bucket::kAttach);
			// The model's origin is the cell centre at height 0 (standInOrigin).
			RE::NiTransform at;
			at.translate = { (cx + 0.5f) * kCellSize, (cy + 0.5f) * kCellSize, 0.0f };
			res.node->local = cell3D->world.Invert() * at;
			cell3D->AttachChild(res.node.get(), false);  // appended: the cell node's own children keep their slots
			RE::NiUpdateData update{};
			res.node->Update(update);
			const double attachMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			if (prof::Enabled())
				prof::NoteSlowest("standin", path, attachMs);
			logger::info("stand-ins: {} {},{} attached (load {:.1f} ms, attach {:.2f} ms)", list, cx, cy, res.loadMs, attachMs);
		}

		void attach(RE::FormID cellId)
		{
			auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(cellId);
			if (!cell || !cell->IsExteriorCell() || !cell->IsAttached())
				return;
			auto& data = cell->GetRuntimeData();
			if (!data.worldSpace || cell == data.worldSpace->persistentCell)
				return;
			const auto* xy = cell->GetCoordinates();
			RE::NiNode* cell3D = data.loadedData ? data.loadedData->cell3D.get() : nullptr;
			const char* world = data.worldSpace->GetFormEditorID();
			if (!xy || !cell3D || !world || !*world)
				return;
			// The current season's stand-ins when it has its own (Seasons of Skyrim), else the default ones.
			const std::string list = SeasonalListName(world, "standins");
			if (!lists.has(list, xy->cellX, xy->cellY))
				return;
			const std::string name = nodeName(list, xy->cellX, xy->cellY);
			if (attached(*cell3D, name))
				return;

			const std::string path = std::format("lodlite\\standins\\{}\\{}.{}.nif", list, xy->cellX, xy->cellY);
			if (!CloneLoaderFailed()) {
				if (inflight.contains(cellId))
					return;
				inflight.insert(cellId);
				CloneRequest req;
				req.model = path;
				req.applyTextureSwaps = false;
				req.applyDirectionalMaterial = false;
				req.priority = true;
				QueueCloneLoad(std::move(req), [cellId, worldName = std::string(world), list, cx = xy->cellX, cy = xy->cellY, path](CloneResult res) {
					finishAttach(cellId, worldName, list, cx, cy, path, std::move(res));
				});
				return;
			}

			// Fallback when the background Havok loader is unavailable.
			const auto t0 = std::chrono::steady_clock::now();
			prof::Scope profScope(prof::Bucket::kStandIn);
			detachOtherSeasons(*cell3D, world, name);
			RE::NiPointer<RE::NiNode> model;
			const RE::BSModelDB::DBTraits::ArgsType args{};
			if (RE::BSModelDB::Demand(path.c_str(), model, args) != RE::BSResource::ErrorCode::kNone || !model) {
				logger::warn("stand-ins: cannot load meshes\\{}", path);
				return;
			}
			// A copy: the model database keeps the loaded one for the next time the cell loads.
			RE::NiPointer<RE::NiObject> copy(model->Clone());
			RE::NiNode* node = copy ? copy->AsNode() : nullptr;
			if (!node)
				return;
			// The model's origin is the cell centre at height 0 (standInOrigin).
			RE::NiTransform at;
			at.translate = { (xy->cellX + 0.5f) * kCellSize, (xy->cellY + 0.5f) * kCellSize, 0.0f };
			node->local = cell3D->world.Invert() * at;
			cell3D->AttachChild(node, false);  // appended: the cell node's own children keep their slots
			RE::NiUpdateData update{};
			node->Update(update);
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			if (prof::Enabled())
				prof::NoteSlowest("standin", path, ms);
			logger::info("stand-ins: {} {},{} attached ({:.1f} ms)", list, xy->cellX, xy->cellY, ms);
		}

		class CellLoaded final : public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent* a_event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override
			{
				// Sent by the cell loader, on whichever thread finished the cell: the scene graph
				// is changed from the main thread, with the cell looked up again there.
				if (a_event && a_event->cell && a_event->cell->IsExteriorCell()) {
					const RE::FormID id = a_event->cell->GetFormID();
					engine::QueueMainThreadTask([id] { attach(id); });
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};
	}

	void InstallStandIns()
	{
		StartCloneLoader();
		static CellLoaded sink;
		auto* events = RE::ScriptEventSourceHolder::GetSingleton();
		if (!events) {
			logger::error("stand-ins: no script event source, stand-ins off");
			return;
		}
		events->AddEventSink<RE::TESCellFullyLoadedEvent>(&sink);
		logger::info("stand-ins: watching cell loads");
	}
}
