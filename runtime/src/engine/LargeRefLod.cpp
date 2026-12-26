#include "engine/LargeRefLod.h"

#include "engine/CallHook.h"
#include "engine/TerrainLod.h"
#include "util/Profile.h"

namespace lodlite::engine {

namespace {

	// BGSLargeRefData (TESWorldSpace + 0x250) in 1.6.1170, from the functions with Address
	// Library IDs 18236 (cell entered the large-ref grid), 18221 (ref attached) and 18231 (cell ready?).
	constexpr std::ptrdiff_t kFilteredOffset = 0x60;  // BSTHashMap<cell key, FormID*>: [count, ids...]
	constexpr std::ptrdiff_t kLockOffset = 0x90;      // BSSpinLock guarding the maps
	constexpr std::ptrdiff_t kCountdownOffset = 0xC8;  // BSTHashMap<cell key, CellCountdown>
	constexpr std::ptrdiff_t kLargeRefDataOffset = 0x250;  // in TESWorldSpace

	struct CellCountdown
	{
		std::uint32_t hideAtMs;  // engine tick (ms) after which the cell's large-ref LOD may hide; ~0 while counting
		std::uint32_t pending;   // refs still to attach; ~0 once hideAtMs is set
	};
	static_assert(sizeof(CellCountdown) == 8);
	constexpr std::uint32_t kUnset = 0xFFFFFFFF;

	using CellLists = RE::BSTHashMap<std::uint32_t, RE::FormID*>;
	using Countdowns = RE::BSTHashMap<std::uint32_t, CellCountdown>;

	std::byte* LargeRefData(RE::TESWorldSpace* a_world)
	{
		return reinterpret_cast<std::byte*>(a_world) + kLargeRefDataOffset;
	}

	LargeRefListener* s_listener = nullptr;

	RE::TESWorldSpace* WorldOf(RE::BGSLargeRefData* a_data)
	{
		return reinterpret_cast<RE::TESWorldSpace*>(reinterpret_cast<std::byte*>(a_data) - kLargeRefDataOffset);
	}

	// Removes the 0 entries (RNAM refs that resolved to no form) from a cell's list, in place.
	std::uint32_t DropEmptyEntries(RE::FormID* a_list)
	{
		const std::uint32_t count = a_list[0];
		std::uint32_t kept = 0;
		for (std::uint32_t i = 0; i < count; ++i)
			if (a_list[1 + i] != 0)
				a_list[1 + kept++] = a_list[1 + i];
		a_list[0] = kept;
		return count - kept;
	}

	// sub_14028CDE0 starts the cell's countdown with one pending ref per list entry it cannot
	// attach yet, 0 entries included; those never load, so the count never reaches the end and
	// the cell's large-ref LOD stays drawn over the loaded full models.
	struct CellEnteredGrid
	{
		static void thunk(RE::BGSLargeRefData* a_data, std::int32_t a_x, std::int32_t a_y)
		{
			const bool taken = s_listener && s_listener->CellEntering(WorldOf(a_data), a_x, a_y);
			std::uint32_t dropped = 0;
			auto* base = reinterpret_cast<std::byte*>(a_data);
			{
				RE::BSSpinLockGuard guard(*reinterpret_cast<RE::BSSpinLock*>(base + kLockOffset));
				auto& lists = *reinterpret_cast<CellLists*>(base + kFilteredOffset);
				if (auto it = lists.find(CellKey(a_x, a_y)); it != lists.end() && it->second) {
					if (taken)
						it->second[0] = 0;  // the engine queues and marks nothing in this cell
					else
						dropped = DropEmptyEntries(it->second);
				}
			}
			if (dropped)
				logger::info("cell {},{}: {} empty large ref entries dropped", a_x, a_y, dropped);
			func(a_data, a_x, a_y);
			if (taken) {
				// With nothing pending the engine set the hide time to now + fade: wait for the listener.
				RE::BSSpinLockGuard guard(*reinterpret_cast<RE::BSSpinLock*>(base + kLockOffset));
				auto& countdowns = *reinterpret_cast<Countdowns*>(base + kCountdownOffset);
				if (auto it = countdowns.find(CellKey(a_x, a_y)); it != countdowns.end())
					it->second = { kUnset, 1 };
			}
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	// sub_14028D1C0 (ID 18237) removes a cell's countdown when it leaves the large-ref grid; called
	// from the grid update (ID 18235) and the clear-all (ID 18233, world change).
	struct CellLeftGrid
	{
		static std::int64_t thunk(RE::BGSLargeRefData* a_data, std::int16_t a_x, std::uint16_t a_y)
		{
			const auto r = func(a_data, a_x, a_y);
			if (s_listener)
				s_listener->CellLeft(WorldOf(a_data), a_x, static_cast<std::int16_t>(a_y));
			return r;
		}

		static inline REL::Relocation<decltype(thunk)> func;
	};

	// The engine re-runs a LOD node's segment update only when the node's level or fade state changes;
	// a cell whose hide time merely expires is not revisited, so its large-ref LOD stays drawn until
	// something else touches the node. Each cell's update is run once after its time passes.
	constexpr std::uint32_t kCheckMs = 250;

	// Per terrain manager (each has its own quadtree): main thread only (terrain tick).
	struct HandledCell
	{
		std::uint32_t hideAtMs = 0;
		const std::byte* block = nullptr;  // loaded objectBlock updated; reloads get a new block
	};
	struct RefreshState
	{
		std::uint32_t lastCheckMs = 0;
		RE::TESWorldSpace* world = nullptr;
		std::unordered_map<std::uint32_t, HandledCell> refreshed;  // cell key -> hide time + block handled
	};
	std::unordered_map<std::byte*, RefreshState> s_refresh;

	void RefreshExpired(std::byte* a_manager)
	{
		auto& st = s_refresh[a_manager];
		const std::uint32_t now = TickMs();
		if (now - st.lastCheckMs < kCheckMs)
			return;
		st.lastCheckMs = now;
		prof::Scope profScope(prof::Bucket::kRefresh, 0);
		auto* world = TerrainWorld(a_manager);
		if (!world)
			return;
		if (world != st.world) {  // cell keys of the last world mean nothing here
			st.refreshed.clear();
			st.world = world;
		}
		auto& refreshed = st.refreshed;

		std::vector<std::uint32_t> due, dueHideAt;  // cell keys, and their hide times
		{
			auto* data = LargeRefData(world);
			RE::BSSpinLockGuard guard(*reinterpret_cast<RE::BSSpinLock*>(data + kLockOffset));
			auto& countdowns = *reinterpret_cast<Countdowns*>(data + kCountdownOffset);
			std::erase_if(refreshed, [&](const auto& e) {
				auto it = countdowns.find(e.first);
				return it == countdowns.end() || it->second.hideAtMs != e.second.hideAtMs;
			});
			for (auto& [key, c] : countdowns) {
				if (c.hideAtMs == kUnset || static_cast<std::int32_t>(now - c.hideAtMs) <= 0)
					continue;
				if (const auto it = refreshed.find(key); it != refreshed.end()) {
					// If the node's object LOD block was unloaded and reloaded (occlusion or
					// teleport/world change) while countdowns kept the same hideAtMs, re-run
					// UpdateSegments so the reloaded block hides its -LargeRef segments too.
					if (LoadedObjectBlock(a_manager, key) == it->second.block)
						continue;
					refreshed.erase(it);
				}
				due.push_back(key);
				dueHideAt.push_back(c.hideAtMs);
			}
		}
		// Only cells whose node was updated count as handled; the others (block still loading, or no
		// level-4 node there) are tried again next check, a quadtree walk each.
		const auto reached = RefreshCellSegments(a_manager, due);
		profScope.SetCount(static_cast<std::uint32_t>(due.size()));
		for (std::size_t i = 0; i < due.size(); ++i)
			if (reached[i])
				refreshed.emplace(due[i], HandledCell{ dueHideAt[i], reached[i] });
	}

}

void InstallLargeRefLodFix(LargeRefListener* a_listener)
{
	// Callers of CellEntered (SE 17821, AE 18236):
	//   - caller 1: SE 17817 / AE 18232 (+0x99)
	//   - caller 2: AE 18234 (+0xE9); on SE 1.5.97, 17819 calls 17817 directly rather than inlining it.
	// Callers of CellLeft (SE 17822, AE 18237):
	//   - caller 1: SE 17818 (+0x151) / AE 18233 (+0x201)
	//   - caller 2: SE 17820 (+0x1D7) / AE 18235 (+0x1F6)
	const bool enter1 = HookCall<CellEnteredGrid>(REL::RelocationID(17817, 18232), REL::RelocationID(17821, 18236), 0x140, 0, 0x99, "large ref LOD fix");
	const bool enter2 = REL::Module::IsSE() ||
		HookCall<CellEnteredGrid>(REL::RelocationID(0, 18234), REL::RelocationID(0, 18236), 0x180, 0, 0xE9, "large ref LOD fix");
	if (!enter1 || !enter2 || !InstallTerrainTick())
		return;
	AddTerrainTick(RefreshExpired);
	logger::info("large ref LOD fix installed");
	if (!a_listener)
		return;
	const std::ptrdiff_t leave1Hint = REL::Module::IsSE() ? 0x151 : 0x201;
	const std::ptrdiff_t leave2Hint = REL::Module::IsSE() ? 0x1D7 : 0x1F6;
	if (!HookCall<CellLeftGrid>(REL::RelocationID(17818, 18233), REL::RelocationID(17822, 18237), 0x300, 0, leave1Hint, "large ref grid") ||
		!HookCall<CellLeftGrid>(REL::RelocationID(17820, 18235), REL::RelocationID(17822, 18237), 0x300, 0, leave2Hint, "large ref grid")) {
		logger::error("large ref grid: cell-left hook not installed, no listener");
		return;
	}
	s_listener = a_listener;
}

bool HideCellLargeRefLod(RE::TESWorldSpace* a_world, std::int32_t a_x, std::int32_t a_y)
{
	auto* data = LargeRefData(a_world);
	RE::BSSpinLockGuard guard(*reinterpret_cast<RE::BSSpinLock*>(data + kLockOffset));
	auto& countdowns = *reinterpret_cast<Countdowns*>(data + kCountdownOffset);
	const auto it = countdowns.find(CellKey(a_x, a_y));
	if (it == countdowns.end())
		return false;
	// A hide time already past: RefreshExpired runs the node's segment update.
	it->second = { TickMs() - 1, kUnset };
	return true;
}

}
