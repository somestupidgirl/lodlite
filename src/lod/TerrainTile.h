#pragma once
// Terrain LOD tiles (.btr, M5): the mesh of one quadtree node from the exact heights object LOD
// is clipped against (world::Terrain), so terrain and object LOD come from the same data. A level
// L node covers L x L cells; its grid has the same number of steps a side at every level, on the
// LAND vertex lattice (128 u apart at level 4: every LAND vertex; 256 u at 8, ...). Skirts hang
// from the edges and hide cracks against neighbours drawn at another level. Water: a quad per
// cell whose water is above some of the tile's ground in it (cells without LAND: the world's
// default height).
#include "LodSettings.h"
#include "world/Terrain.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lodlite::vfs {
class AssetSource;
}

namespace lodlite::lod {

struct TerrainTileConfig {
	int resolution = 128;    // grid steps a side; level * 32 must be a multiple of it
	float skirtDepth = 512;  // world units; deeper where the edge bends more or simplification allows more (see buildTerrainTile)
	// World units the surface may leave the grid by (meshoptimizer, absolute error); nullopt:
	// kTerrainErrorPerLevel * level; 0: the full grid.
	std::optional<float> maxError;
};

// 6 u per level: Tamriel L4 1.29M vertices at mean / p95 error 8.6 / 24.7 (xLODGen 1.48M at
// 8.5 / 22.7); L8-L32 2-4x below xLODGen's error with fewer vertices (journal 2026-11-21).
constexpr float kTerrainErrorPerLevel = 6.0f;

struct TerrainWaterCell {
	int x = 0, y = 0;  // cell offset in the tile, 0 .. level - 1
	float height = 0;  // world units
};

struct TerrainTile {
	std::vector<std::array<float, 3>> positions;  // world units, relative to the node corner
	std::vector<std::array<uint32_t, 3>> triangles;
	size_t surfaceVertices = 0;        // the surface (the grid, row (y) major, when not simplified); skirt vertices follow
	size_t defaultHeightVertices = 0;  // grid vertices no cell has LAND for (world default height)
	std::vector<TerrainWaterCell> water;
};

// The node (level, x, y: its corner cell) as a grid with skirts; nullopt when no cell of it has
// LAND. The grid is simplified to cfg.maxError, its edge too (locking it kept 512 vertices a
// tile: +20% vertices at the same error); the skirts hide the cracks between neighbours, as in
// xLODGen's tiles. Throws std::invalid_argument when the resolution does not fit the lattice.
std::optional<TerrainTile> buildTerrainTile(const world::Terrain& terrain, int level, int x, int y, const TerrainTileConfig& cfg = {});

// meshes\terrain\<world>\<world>.<level>.<x>.<y>.btr; season (Seasons of Skyrim's WIN, SPR, SUM,
// AUT): <world>.<level>.<x>.<y>.<season>.btr.
std::string terrainTilePath(std::string_view world, int level, int x, int y, std::string_view season = {});
// textures\terrain\<world>\<world>.<level>.<x>.<y>.dds (normal: _n.dds), as the tile names them;
// season: <...>.<season>.dds and <...>.<season>_n.dds.
std::string terrainTexturePath(std::string_view world, int level, int x, int y, bool normal = false, std::string_view season = {});

// The tile as a .btr: UVs over the node (v down, as the engine's and xLODGen's terrain textures),
// textures textures\terrain\<world>\<world>.<level>.<x>.<y>.dds + _n, water cells in one shape
// per height with one segment per cell at level 4 (the engine hides a loaded cell's water), in one
// shape above, as xLODGen writes them.
std::vector<uint8_t> writeTerrainTile(const TerrainTile& tile, std::string_view world, int level, int x, int y, std::string_view season = {});

// A terrain LOD tile as stored (.btr, ours or another tool's): the land shape and the water
// cells (shapes with no shader property, any number of cells each). Other shapes (the backdrops some
// level-32 tiles carry) are left out. nullopt when it cannot be parsed or has no land shape.
std::optional<TerrainTile> readTerrainTile(const std::vector<uint8_t>& bytes);

// The terrain LOD tiles assets holds for a world over its tree, by level, coarse first, positions
// in world units. Only nodes with a cell without LAND are read (where LAND is, its heights are
// exact). Empty when there is none.
std::vector<std::vector<TerrainTile>> readTerrainLodBeyondLand(const vfs::AssetSource& assets, std::string_view world, const LodSettings& tree, const world::Terrain& terrain,
	unsigned threads = 0);

// A tile mesh (ours or another tool's) measured against the exact heights: one entry per LAND
// vertex of the node (its world lattice indices), the mesh surface height there minus the LAND
// height (nullopt: no triangle covers it). positions relative to the node corner; triangles with
// no ground-plane area (skirts) are ignored.
struct HeightError {
	int i = 0, j = 0;  // world lattice (Terrain::vertexHeight)
	std::optional<float> error;
};
std::vector<HeightError> heightErrors(const world::Terrain& terrain, int level, int x, int y, const std::vector<std::array<float, 3>>& positions,
	const std::vector<std::array<uint32_t, 3>>& triangles);

}
