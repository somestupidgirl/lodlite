#pragma once
// Terrain LOD of a world (6d): for each node of the LOD tree with LAND, the tile mesh
// (TerrainTile) and its diffuse and normal map (TerrainBake), written together: the mesh names
// textures\terrain\<world>\..., so a tile never ships with another tool's textures. Rebuilt per
// node when its inputs change: the heights and water of its cells and the ring the slope reads,
// their LAND layers and vertex colours, the files the landscape textures resolve to, the installed
// tiles under its cells without LAND, and the settings; lodlite\<world>.terrain keeps the keys of
// the last build. Nodes without LAND are left to the installed terrain LOD (6e).
#include "LodSettings.h"
#include "TerrainBake.h"
#include "TerrainTile.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace lodlite::vfs {
class AssetSource;
}
namespace lodlite::world {
struct WorldModel;
class Terrain;
class TerrainLayers;
}

namespace lodlite::lod {

struct TerrainLodConfig {
	TerrainTileConfig mesh;
	TerrainBakeConfig bake;  // its size: the finest level's textures
	uint32_t coarseSize = 256;  // texture side above the finest level (as xLODGen: 512 at level 4, 256 above)
	// The game ini's [Landscape] sDefaultLandDiffuseTexture / sDefaultLandNormalTexture (empty: not
	// set; defaultTerrainMaterial).
	std::string defaultDiffuse, defaultNormal;
	unsigned threads = 0;  // 0: one per hardware thread
};

struct TerrainLodInputs {
	const world::Terrain& terrain;
	const world::TerrainLayers& layers;
	const world::WorldModel& model;
	const vfs::AssetSource& assets;  // without lodlite's outputs (lod::openInputs)
	const LodSettings& tree;
	std::string world;  // editor ID
	// Seasons of Skyrim suffix (WIN, SPR, SUM, AUT; lod/Seasons), layers with the season's land
	// texture swaps: files <world>.<level>.<x>.<y>.<season>.btr / .dds / _n.dds and keys
	// lodlite\<world>.<season>.terrain. A node whose inputs are the default build's (no swapped
	// texture in it) gets the default files hard-linked (copied where links fail): build the default
	// first. Nodes left to the installed terrain LOD get seasonal copies of it, unless a mod has them
	// already: the plugin loads every node from its seasonal name. Empty: the default build.
	std::string season;
};

struct TerrainLodLevelStats {
	size_t nodes = 0;      // nodes with LAND
	size_t built = 0;      // inputs changed (or first build): written
	size_t unchanged = 0;  // same inputs as the last build: skipped
	size_t removed = 0;    // nodes of the last build that no longer have LAND: files deleted
	size_t linked = 0;     // seasonal build: the default build's files linked (same inputs)
	size_t vertices = 0;   // of the tiles built
};

struct TerrainLodStats {
	std::map<int, TerrainLodLevelStats> levels;
	TerrainBakeStats bake;  // of the tiles built
	size_t decodes = 0, unreadable = 0;  // TerrainTextureCache
	size_t installedCopies = 0, installedKept = 0;  // seasonal build: installed tiles copied to seasonal names this run / unchanged
	double seconds = 0;
};

// What the settings add to a world's inputs key (lod::worldLodSharedKey).
uint64_t terrainLodKey(const TerrainLodConfig& cfg);

// Builds the nodes whose inputs changed into out (meshes\terrain\<world>\, textures\terrain\<world>\)
// and deletes the files of nodes that no longer have LAND.
TerrainLodStats buildTerrainLod(const TerrainLodInputs& in, const std::filesystem::path& out, const TerrainLodConfig& cfg = {});

// Deletes the world's terrain LOD files and keys (terrain LOD switched off, world dropped); the
// number of files deleted.
// season: that season's files only.
size_t removeTerrainLod(const std::filesystem::path& out, std::string_view world, std::string_view season = {});

// Every file of the last build (of the season) is in place (true when there was none).
bool terrainLodPresent(const std::filesystem::path& out, std::string_view world, std::string_view season = {});

}
