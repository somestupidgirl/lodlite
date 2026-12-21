#pragma once
// Conservative, zero-plugin TVDT occlusion file (Data\lodlite\<world>.tvdt) built alongside
// object/terrain LOD and read at runtime by lodlite.dll's BGSTerrainNode::CheckVisibility hook.
//
// Height model (2x2 sub-cells per exterior cell, 2048 units per sub-cell):
//   - Blocker: strictly min(LAND) per sub-cell (never objects, never water, never non-LAND cells).
//   - Target:  max(LAND, water, object/tree top) per sub-cell; 4 quadrant maxima per LOD4 block.
//   - Eye:     max(LAND, water, object/tree/child-world top) + eye margin per sub-cell.
// Every LOD4 block visible from any eye sub-cell of cell (cx, cy) sets its bit and all ancestor
// bits in the world's TvdtLayout quadtree.
#include "LodSettings.h"
#include "ObjectChunk.h"
#include "OcclusionTree.h"
#include "TreeImpostors.h"
#include "world/Model.h"
#include "world/Terrain.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace lodlite::lod {

inline constexpr char kTvdtFileMagic[8] = {'L', 'O', 'D', 'T', 'V', 'D', 'T', '1'};
inline constexpr uint32_t kTvdtFileVersion = 1;

struct TvdtFileHeader {
	char magic[8]{};
	uint32_t version = 0;
	uint32_t bytesPerCell = 0;
	uint32_t nodeCount = 0;
	int32_t minX = 0;
	int32_t minY = 0;
	int32_t width = 0;
	int32_t height = 0;
	uint32_t cellCount = 0;
	uint64_t hash = 0;
};
static_assert(sizeof(TvdtFileHeader) == 48);

struct OcclusionFileStats {
	size_t cells = 0;
	double avgVisiblePct = 0.0;
	double seconds = 0.0;
	bool written = false;
	bool unchanged = false;
};

// Data-relative location: lodlite\<world>.tvdt.
std::string tvdtFilePath(std::string_view worldEditorId);

// True when a valid lodlite\<world>.tvdt matching 'settings' is present on disk (or when
// 'settings' has no TVDT layout, in which case no file is expected).
bool tvdtFileCurrent(const std::filesystem::path& out, std::string_view worldEditorId, const LodSettings& settings);

// Deletes lodlite\<world>.tvdt if present. Returns 1 if removed, 0 otherwise.
size_t removeTvdtFile(const std::filesystem::path& out, std::string_view worldEditorId);

// Computes (or skips when unchanged) Data\lodlite\<world>.tvdt for one worldspace.
OcclusionFileStats writeWorldTvdt(const std::filesystem::path& out, const world::WorldModel& model, uint32_t worldId,
	const world::Terrain& terrain, const LodSettings& settings, const LodModelIndex* lodModels, const vfs::AssetSource& assets,
	MeshCache& meshes, const TreeImpostorCache* impostors, const RotationConvention& rotation, unsigned threads);

}
