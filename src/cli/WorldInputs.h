#pragma once
// What the per-world commands (scan, refs, sizes, alttex, oracle, audit, chunk, lodcompare) read:
// the load order without lodlite's outputs, the world model and the --world worldspace; the files
// and LOD model index; and the world's refs as the world build walks them.
#include "Cli.h"

#include "LodModels.h"
#include "ObjectChunk.h"
#include "esp/LoadOrder.h"
#include "vfs/Mo2Assets.h"
#include "world/Builder.h"

#include <memory>

namespace lodlite::cli {

struct WorldInputs {
	vfs::Mo2Instance mo2;
	std::vector<std::string> problems;
	std::vector<std::pair<std::string, fs::path>> files;
	esp::LoadOrder lo;
	world::BuildStats stats;
	world::WorldModel model;
	uint32_t worldId = 0;
	const world::Worldspace* world = nullptr;  // --world; null when not in the load order

	// toWrite: --out is marked as lodlite output first, so it is not read (openToWrite).
	explicit WorldInputs(const Args& a, bool toWrite = false);
	WorldInputs(const WorldInputs&) = delete;  // lo and model are read through references
	WorldInputs& operator=(const WorldInputs&) = delete;
};

// Adds mo2's inactive terrain LOD generation plugin (Mo2Instance::terrainOnlyPlugin) to lo for the
// terrain readers alone, after the official masters (where xLODGen users load it); its name, or
// empty when there is none.
std::string addTerrainOnlyPlugin(esp::LoadOrder& lo, const vfs::Mo2Instance& mo2, std::vector<std::string>* problems);

// False after "worldspace W not found" when --world is not in the load order.
bool hasWorld(const WorldInputs& in, const Args& a);

// The inputs, or null (after printing why) when --world is not in the load order.
std::unique_ptr<WorldInputs> openWorld(const Args& a, bool toWrite = false);

// The load order's files (loose and archived) and the LOD models found by file name.
struct WorldAssets {
	vfs::Mo2Assets assets;
	lod::LodModelIndex lodModels;

	WorldAssets(const WorldInputs& in, const Args& a);
};

// The world's refs (merged child worlds included, in req.merged) as the world build walks them,
// the parent twins, and a request at the level over the whole world (classifyRef). in.world must
// be set.
struct WorldRefs {
	lod::ChunkRequest req;
	std::vector<lod::ChunkRef> refs;
	lod::ParentTwins twins;

	WorldRefs(const WorldInputs& in, const WorldAssets& wa, int level);
	WorldRefs(const WorldRefs&) = delete;  // twins points at refs
	WorldRefs& operator=(const WorldRefs&) = delete;
};

}
