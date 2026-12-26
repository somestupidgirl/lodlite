#include "engine/TerrainLod.h"

#include "engine/CallHook.h"

namespace lodlite::engine {

namespace {

	// Object LOD quadtree node: 80 bytes, four children in one block.
	struct LodNode
	{
		static std::uint32_t Level(const std::byte* a_node) { return (*reinterpret_cast<const std::uint32_t*>(a_node + 0x40) >> 21) & 0x3FC; }
		static std::int32_t X(const std::byte* a_node) { return *reinterpret_cast<const std::int16_t*>(a_node + 0x48); }
		static std::int32_t Y(const std::byte* a_node) { return *reinterpret_cast<const std::int16_t*>(a_node + 0x4A); }
		static std::byte* Children(const std::byte* a_node) { return *reinterpret_cast<std::byte* const*>(a_node + 0x30); }
		// The segment update's own guard (ID 31847; 1.7.104: 523589): the node's object LOD block (+0x10) is there and its
		// state (+0xC, bits 28-30) is 3 or 4; otherwise the update does nothing.
		static const std::byte* LoadedBlock(const std::byte* a_node)
		{
			const auto* block = *reinterpret_cast<const std::byte* const*>(a_node + 0x10);
			if (!block)
				return nullptr;
			const auto state = *reinterpret_cast<const std::uint32_t*>(block + 0xC) & 0x70000000;
			return (state == 0x30000000 || state == 0x40000000) ? block : nullptr;
		}
		static constexpr std::ptrdiff_t kSize = 80;

		// The level-4 node (16 cells, one segment each) holding the cell, or null.
		static std::byte* Find(std::byte* a_root, std::int32_t a_x, std::int32_t a_y)
		{
			std::byte* node = a_root;
			while (node && Level(node) > 4) {
				std::byte* children = Children(node);
				std::byte* next = nullptr;
				for (int i = 0; children && i < 4 && !next; ++i) {
					std::byte* c = children + i * kSize;
					const auto size = static_cast<std::int32_t>(Level(c));
					if (a_x >= X(c) && a_x < X(c) + size && a_y >= Y(c) && a_y < Y(c) + size)
						next = c;
				}
				node = next;
			}
			return node && Level(node) == 4 ? node : nullptr;
		}
	};

	std::vector<TerrainTick> s_ticks;  // added at load
	bool s_installed = false;
	REL::Relocation<void (*)(std::byte*)> s_updateSegments;

	// The terrain manager's per-frame round-robin node update:
	// SE: BGSTerrainManager::Update (31017) -> RoundRobinUpdate (31041)
	// AE: BGSTerrainManager::Update (31802) -> RoundRobinUpdate (31828)
	struct RoundRobinUpdate
	{
		static void thunk(std::byte* a_manager, std::byte* a_node, void* a_3, void* a_4, std::uint8_t a_5)
		{
			func(a_manager, a_node, a_3, a_4, a_5);
			for (const auto tick : s_ticks)
				tick(a_manager);
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

}

std::uint32_t TickMs()
{
	static REL::Relocation<std::uint32_t*> tick{ REL::RelocationID(523662, 410201) };
	return *tick;
}

std::uint32_t CellKey(std::int32_t a_x, std::int32_t a_y)
{
	return static_cast<std::uint16_t>(a_y) | (static_cast<std::uint32_t>(a_x) << 16);
}

bool InstallTerrainTick()
{
	if (!s_installed) {
		const auto ver = REL::Module::get().version();
		// UpdateSegments was renumbered from 31847 to 523589 in Address Library format 5 (1.7.99+).
		if (ver >= SKSE::RUNTIME_SSE_1_7_99)
			s_updateSegments = REL::Relocation<void (*)(std::byte*)>{ REL::ID(523589) };
		else
			s_updateSegments = REL::Relocation<void (*)(std::byte*)>{ REL::RelocationID(31060, 31847) };

		std::ptrdiff_t hint = 0x2A1;
		if (REL::Module::IsSE())
			hint = 0x26D;
		else if (ver < SKSE::RUNTIME_SSE_1_6_1130)
			hint = 0x262;
		s_installed = HookCall<RoundRobinUpdate>(REL::RelocationID(31017, 31802), REL::RelocationID(31041, 31828), 0x480, 0, hint, "terrain tick");
	}
	return s_installed;
}

void AddTerrainTick(TerrainTick a_tick)
{
	s_ticks.push_back(a_tick);
}

RE::TESWorldSpace* TerrainWorld(std::byte* a_manager)
{
	return *reinterpret_cast<RE::TESWorldSpace**>(a_manager + 0x8);
}

const std::byte* LoadedObjectBlock(std::byte* a_manager, std::uint32_t a_cellKey)
{
	auto* root = *reinterpret_cast<std::byte**>(a_manager + 0x10);
	if (!root)
		return nullptr;
	const auto x = static_cast<std::int16_t>(a_cellKey >> 16), y = static_cast<std::int16_t>(a_cellKey & 0xFFFF);
	auto* node = LodNode::Find(root, x, y);
	return node ? LodNode::LoadedBlock(node) : nullptr;
}

std::vector<const std::byte*> RefreshCellSegments(std::byte* a_manager, std::span<const std::uint32_t> a_cells)
{
	std::vector<const std::byte*> reached(a_cells.size(), nullptr);
	auto* root = *reinterpret_cast<std::byte**>(a_manager + 0x10);
	if (!root || a_cells.empty() || !s_updateSegments.address())
		return reached;
	std::vector<std::byte*> nodes;
	for (std::size_t i = 0; i < a_cells.size(); ++i) {
		const auto x = static_cast<std::int16_t>(a_cells[i] >> 16), y = static_cast<std::int16_t>(a_cells[i] & 0xFFFF);
		auto* node = LodNode::Find(root, x, y);
		const auto* block = node ? LodNode::LoadedBlock(node) : nullptr;
		if (!block)
			continue;
		reached[i] = block;
		if (std::ranges::find(nodes, node) == nodes.end())
			nodes.push_back(node);
	}
	for (auto* node : nodes)
		s_updateSegments(node);
	return reached;
}

}
