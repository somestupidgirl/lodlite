#include "lod/Occlusion.h"

#include "engine/CallHook.h"
#include "engine/TerrainLod.h"
#include "util/GamePath.h"
#include "util/Profile.h"

#include <cstdint>
#include <cstring>
#include <format>
#include <fstream>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace lodlite::lod
{
	namespace
	{
		constexpr char kTvdtFileMagic[8] = { 'L', 'O', 'D', 'T', 'V', 'D', 'T', '1' };
		constexpr std::uint32_t kTvdtFileVersion = 1;

		struct TvdtFileHeader
		{
			char magic[8]{};
			std::uint32_t version = 0;
			std::uint32_t bytesPerCell = 0;
			std::uint32_t nodeCount = 0;
			std::int32_t minX = 0;
			std::int32_t minY = 0;
			std::int32_t width = 0;
			std::int32_t height = 0;
			std::uint32_t cellCount = 0;
			std::uint64_t hash = 0;
		};
		static_assert(sizeof(TvdtFileHeader) == 48);

		struct TvdtTable
		{
			std::uint32_t bytesPerCell = 0;
			std::uint32_t nodeCount = 0;
			std::int32_t minX = 0;
			std::int32_t minY = 0;
			std::int32_t width = 0;
			std::int32_t height = 0;
			std::vector<std::int32_t> index;
			std::vector<std::uint8_t> bits;

			bool test(std::int32_t a_cx, std::int32_t a_cy, std::uint32_t a_bit) const noexcept
			{
				if (a_cx < minX || a_cx >= minX + width || a_cy < minY || a_cy >= minY + height)
					return true;
				const auto ix = static_cast<std::size_t>(a_cx - minX);
				const auto iy = static_cast<std::size_t>(a_cy - minY);
				const std::int32_t slot = index[iy * static_cast<std::size_t>(width) + ix];
				if (slot < 0 || a_bit >= nodeCount)
					return true;
				const std::uint8_t* row = bits.data() + static_cast<std::size_t>(slot) * static_cast<std::size_t>(bytesPerCell);
				return ((row[a_bit >> 3] >> (a_bit & 7)) & 1u) != 0;
			}
		};

		class TvdtStore
		{
		public:
			const TvdtTable* get(RE::TESWorldSpace* a_world)
			{
				if (!a_world)
					return nullptr;
				const RE::FormID id = a_world->GetFormID();
				{
					std::shared_lock lock(mutex_);
					if (const auto it = worlds_.find(id); it != worlds_.end())
						return it->second.get();
				}
				std::unique_lock lock(mutex_);
				if (const auto it = worlds_.find(id); it != worlds_.end())
					return it->second.get();
				auto table = load(a_world);
				const TvdtTable* ptr = table.get();
				worlds_.emplace(id, std::move(table));
				return ptr;
			}

		private:
			static std::unique_ptr<TvdtTable> load(RE::TESWorldSpace* a_world)
			{
				const char* edid = a_world->GetFormEditorID();
				if (!edid || !*edid)
					return nullptr;
				const std::string path = std::format("Data\\lodlite\\{}.tvdt", edid);
				std::ifstream in(lodlite::util::GamePath(path), std::ios::binary | std::ios::ate);
				if (!in) {
					logger::info("occlusion: no {} (using vanilla TVDT)", path);
					return nullptr;
				}
				const auto fileSize = static_cast<std::uint64_t>(in.tellg());
				in.seekg(0, std::ios::beg);
				TvdtFileHeader hdr{};
				if (fileSize < sizeof(hdr) || !in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
					logger::warn("occlusion: unreadable header in {} (using vanilla TVDT)", path);
					return nullptr;
				}
				if (std::memcmp(hdr.magic, kTvdtFileMagic, sizeof(kTvdtFileMagic)) != 0 || hdr.version != kTvdtFileVersion) {
					logger::warn("occlusion: unsupported format/version {} in {} (using vanilla TVDT)", hdr.version, path);
					return nullptr;
				}
				if (hdr.width <= 0 || hdr.height <= 0 || hdr.bytesPerCell == 0 || hdr.nodeCount == 0 ||
					hdr.nodeCount > hdr.bytesPerCell * 8u) {
					logger::warn("occlusion: invalid geometry in {} (using vanilla TVDT)", path);
					return nullptr;
				}
				const std::uint64_t gridCells = static_cast<std::uint64_t>(hdr.width) * static_cast<std::uint64_t>(hdr.height);
				const std::uint64_t indexBytes = gridCells * sizeof(std::int32_t);
				const std::uint64_t bitsBytes = static_cast<std::uint64_t>(hdr.cellCount) * static_cast<std::uint64_t>(hdr.bytesPerCell);
				if (gridCells > 1024ull * 1024ull || fileSize != sizeof(hdr) + indexBytes + bitsBytes) {
					logger::warn("occlusion: size mismatch in {} (using vanilla TVDT)", path);
					return nullptr;
				}

				auto t = std::make_unique<TvdtTable>();
				t->bytesPerCell = hdr.bytesPerCell;
				t->nodeCount = hdr.nodeCount;
				t->minX = hdr.minX;
				t->minY = hdr.minY;
				t->width = hdr.width;
				t->height = hdr.height;
				t->index.resize(static_cast<std::size_t>(gridCells));
				t->bits.resize(static_cast<std::size_t>(bitsBytes));
				if (!in.read(reinterpret_cast<char*>(t->index.data()), static_cast<std::streamsize>(indexBytes)) ||
					!in.read(reinterpret_cast<char*>(t->bits.data()), static_cast<std::streamsize>(bitsBytes))) {
					logger::warn("occlusion: read failed on {} (using vanilla TVDT)", path);
					return nullptr;
				}
				const auto maxSlot = static_cast<std::int32_t>(hdr.cellCount);
				for (std::int32_t& slot : t->index) {
					if (slot < -1 || slot >= maxSlot)
						slot = -1;
				}
				logger::info("occlusion: loaded {} ({} cells, {}x{} from {},{})", path, hdr.cellCount, hdr.width, hdr.height, hdr.minX, hdr.minY);
				return t;
			}

			std::shared_mutex mutex_;
			std::unordered_map<RE::FormID, std::unique_ptr<TvdtTable>> worlds_;
		};

		TvdtStore s_store;
		bool s_installed = false;

		using CheckVisFn = std::uint8_t (*)(std::byte*, RE::TESObjectCELL*, std::uint8_t);

		std::uint8_t checkVisibility(std::byte* a_node, RE::TESObjectCELL* a_cell, std::uint8_t a_exact,
			const REL::Relocation<CheckVisFn>& a_orig)
		{
			prof::Scope profScope(prof::Bucket::kOcclusion);
			// Skyrim's native occlusion bypass gates:
			//   bEnableOcclusion (SE 508303, AE 379910): cleared while World Map is open, reset to 1 on close.
			//   bCameraAboveMaxHeight (SE 516109, AE 402260): set while camera is above MHDT + threshold (flying/dragons).
			static REL::Relocation<const std::uint8_t*> enableOcclusion{ REL::RelocationID(508303, 379910) };
			static REL::Relocation<const std::uint8_t*> cameraAboveMax{ REL::RelocationID(516109, 402260) };
			if (*enableOcclusion == 0 || *cameraAboveMax != 0)
				return 1;
			if (!a_node || !a_cell)
				return a_orig(a_node, a_cell, a_exact);
			auto* manager = *reinterpret_cast<std::byte* const*>(a_node);
			auto* world = manager ? engine::TerrainWorld(manager) : nullptr;
			const TvdtTable* table = world ? s_store.get(world) : nullptr;
			if (!table)
				return a_orig(a_node, a_cell, a_exact);
			if (a_cell->IsInteriorCell())
				return 1;
			const auto* xy = a_cell->GetCoordinates();
			if (!xy)
				return 1;
			const std::uint32_t bit = *reinterpret_cast<const std::uint32_t*>(a_node + 0x44);
			if (a_exact != 0)
				return table->test(xy->cellX, xy->cellY, bit) ? 1 : 0;
			for (std::int32_t dy = -1; dy <= 1; ++dy)
				for (std::int32_t dx = -1; dx <= 1; ++dx)
					if (table->test(xy->cellX + dx, xy->cellY + dy, bit))
						return 1;
			return 0;
		}

		// Two call sites to BGSTerrainNode::CheckVisibility (SE 31073, AE 31865) inside BGSTerrainNode::Update (SE 31048, AE 31835):
		//   occurrence 0 (SE +0x49, AE +0x117): a3 = 0 (3x3 cell neighborhood preload/unload gate)
		//   occurrence 1 (SE +0x5B, AE +0x129): a3 = 1 (exact cell show/hide gate)
		struct CheckVisPreload
		{
			static std::uint8_t thunk(std::byte* a_node, RE::TESObjectCELL* a_cell, std::uint8_t a_exact)
			{
				return checkVisibility(a_node, a_cell, a_exact, func);
			}
			static inline REL::Relocation<CheckVisFn> func;
		};

		struct CheckVisShow
		{
			static std::uint8_t thunk(std::byte* a_node, RE::TESObjectCELL* a_cell, std::uint8_t a_exact)
			{
				return checkVisibility(a_node, a_cell, a_exact, func);
			}
			static inline REL::Relocation<CheckVisFn> func;
		};
	}

	bool InstallOcclusion()
	{
		if (s_installed)
			return true;
		const std::ptrdiff_t preloadHint = REL::Module::IsSE() ? 0x49 : 0x117;
		const std::ptrdiff_t showHint = REL::Module::IsSE() ? 0x5B : 0x129;
		const bool h0 = engine::HookCall<CheckVisPreload>(REL::RelocationID(31048, 31835), REL::RelocationID(31073, 31865), 0x340, 0, preloadHint, "occlusion preload");
		const bool h1 = engine::HookCall<CheckVisShow>(REL::RelocationID(31048, 31835), REL::RelocationID(31073, 31865), 0x340, 1, showHint, "occlusion visibility");
		s_installed = h0 && h1;
		if (s_installed)
			logger::info("occlusion: hooked BGSTerrainNode::CheckVisibility");
		return s_installed;
	}
}
