#pragma once
// Landscape texture layers of one worldspace, from the winning LAND of each cell: per quadrant
// (16 x 16 vertex steps) a base texture (BTXT) and alpha layers (ATXT + VTXT, 17 x 17 opacity)
// drawn over it in layer order, and the cell's vertex colours (VCLR). The LTEX they name resolve
// through WorldModel::landTextures (lod/TerrainMaterial). Terrain LOD textures are baked from
// them. Kept apart from Terrain, whose users (object clip, occlusion, tile meshes) need heights
// only; both read world/LandWalk, and a LAND counts only with readable heights, as in Terrain.
#include "esp/LoadOrder.h"

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace lodlite::world {

struct LandAlphaLayer {
	uint32_t texture = 0;  // LTEX (0: the default landscape texture)
	uint16_t order = 0;    // layer number: drawn in this order over the base
	std::array<uint8_t, 17 * 17> opacity{};  // row (y) major over the quadrant, 0..255 (VTXT opacity 0..1)
};

struct LandQuadrant {
	uint32_t base = 0;  // BTXT LTEX (0: none or the default landscape texture)
	std::vector<LandAlphaLayer> alpha;  // by order
};

struct LandCellLayers {
	std::array<LandQuadrant, 4> quadrants;  // 0 south-west, 1 south-east, 2 north-west, 3 north-east
	std::vector<uint8_t> colors;  // VCLR 33 x 33 RGB, row (y) major; empty: none
};

class TerrainLayers {
public:
	static constexpr int kQuadrantSteps = 16, kAlphaGrid = 17;

	// Generated LOD plugins are skipped as in Terrain::build; a deleted LAND keeps the earlier one.
	static TerrainLayers build(const esp::LoadOrder& lo, uint32_t worldId);

	const LandCellLayers* cell(int x, int y) const;
	// A copy with these landscape textures (LTEX -> LTEX) swapped in every base and alpha layer, as
	// Seasons of Skyrim swaps them in game; swappedCells counts the cells that changed.
	TerrainLayers withTextureSwaps(const std::unordered_map<uint32_t, uint32_t>& swaps, size_t* swappedCells = nullptr) const;
	const std::unordered_map<uint64_t, LandCellLayers>& cells() const { return cells_; }

private:
	std::unordered_map<uint64_t, LandCellLayers> cells_;
};

}
