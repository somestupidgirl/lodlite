#pragma once
// The terrain manager's object LOD quadtree (built by sub_14050E430 in 1.6.1170) and its per-frame
// round-robin update, used by the large-ref LOD fix (engine/LargeRefLod).
//
// Each object LOD block draws one segment per cell. The segment update (ID 31847; 1.7.104: 523589) shows or hides a
// node's segments from the state of its cells, but the engine runs it only when a node changes level
// or fade state; LargeRefLod runs it again itself once a cell's hide time passes (RefreshCellSegments).

#include <span>
#include <vector>

namespace lodlite::engine {

// The engine's millisecond tick (the clock of the cells' LOD hide times).
std::uint32_t TickMs();

// Key of an exterior cell in the engine's cell maps: x << 16 | (uint16) y.
std::uint32_t CellKey(std::int32_t a_x, std::int32_t a_y);

using TerrainTick = void (*)(std::byte* a_manager);

// Hooks the round-robin node update (ID 31802+0x2A1); safe to call more than once.
bool InstallTerrainTick();

// a_tick runs after each round-robin node update (main thread, several times a frame: throttle it).
void AddTerrainTick(TerrainTick a_tick);

// The world a terrain manager draws, or null.
RE::TESWorldSpace* TerrainWorld(std::byte* a_manager);

// Loaded object LOD block pointer of the level-4 node holding a cell, or null if not loaded.
const std::byte* LoadedObjectBlock(std::byte* a_manager, std::uint32_t a_cellKey);

// Runs the segment update (ID 31847) of each level-4 node holding one of these cells. Returns, per
// cell, the loaded object LOD block pointer that was updated (or null while the quadtree has no
// root or the node's object LOD block is not loaded).
std::vector<const std::byte*> RefreshCellSegments(std::byte* a_manager, std::span<const std::uint32_t> a_cells);

}
