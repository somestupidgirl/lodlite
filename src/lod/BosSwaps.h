#pragma once
// Deterministic Base Object Swapper (`Data\*_SWAP.ini`) reader and applicator.
//
// Applies deterministic [References], [Transforms], [Forms], and [Forms|<Location/World>] swaps
// directly to WorldModel placements before static/mid-ring/dynamic LOD generation, so LOD matches
// BOS mods (Lightened Skyrim removals/repositioning, Blended Roads, Diverse Windmill Sails/Fences
// deterministic rules, FYX 3D Shack Kit, Bruma Aspen Consistency, etc.). Randomized rules
// (chance < 100%, multi-target pools, random transform ranges) are left untouched.

#include "esp/LoadOrder.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace lodlite::lod {

struct BosStats {
	size_t files = 0;
	size_t refSwaps = 0;
	size_t formSwaps = 0;
	size_t transforms = 0;
	size_t skippedRandom = 0;
	size_t skippedCrossCell = 0;
	std::string sampleCrossCell;
	// Sorted canonical FormKeys of pre-swap bases and unresolved FormID~Plugin targets in *_SWAP.ini,
	// plus sorted lowercased EDID FNV hashes of unresolved EditorID-only base targets, and sorted
	// canonical FormKeys of REGN records referenced in [Forms|<Region>] filters.
	std::vector<uint64_t> extraBaseKeys;
	std::vector<uint64_t> extraBaseEdids;
	std::vector<uint64_t> extraRegionKeys;
};

struct BosFileHash {
	std::string file;
	uint64_t stamp = 0;
	uint64_t content = 0;
};

struct BosKeyResult {
	uint64_t key = 0;
	std::vector<BosFileHash> files;
	std::vector<std::string> changedFiles;  // human-readable diff vs cached lodlite\bos.hashes
	bool cacheStale = false;                // true if bos.hashes should be saved after a successful run
};

// Content hash of deterministic rules in every `*_SWAP.ini` file in Data root, using
// `out\lodlite\bos.hashes` as a stamp->content memo so untouched files are never re-read.
BosKeyResult bosSwapsKeyWithCache(const vfs::AssetSource& assets, const std::filesystem::path& out);
void saveBosHashes(const std::filesystem::path& out, const std::vector<BosFileHash>& files);

// Content hash of deterministic rules in every `*_SWAP.ini` file in Data root.
uint64_t bosSwapsKey(const vfs::AssetSource& assets);

// Applies deterministic BOS swaps in-place on `model`.
BosStats applyBosSwaps(world::WorldModel& model, const esp::LoadOrder& lo, const vfs::AssetSource& assets);

}
