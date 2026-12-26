#pragma once
// Content-hashed, LOD-relevant-only plugin fingerprint cached in lodlite\plugins.hashes.
// Plugins with no world/static/terrain/quest-ref/override-TXST records (e.g. clothing, armor,
// weapon, spell, NPC, follower, UI, MCM mods) contribute nothing to the key, and mtime-only
// touches on LOD plugins do not invalidate the build.
#include "vfs/AssetSource.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace lodlite::lod {

struct PluginFileHash {
	std::string plugin;
	uint64_t stamp = 0;
	uint64_t directHash = 0;    // non-zero when plugin has LOD-relevant GRUPs, QUST object refs, or override TXSTs
	uint64_t txstOnlyHash = 0;  // non-zero when directHash == 0 and plugin defines brand-new TXST records
	std::vector<std::string> masters;
};

struct PluginKeyResult {
	uint64_t key = 0;
	std::vector<PluginFileHash> files;
	std::vector<std::string> changedPlugins;  // added/removed/modified/reordered LOD-relevant plugins
	bool cacheStale = false;
};

PluginKeyResult pluginLodKeyWithCache(const vfs::AssetSource& assets,
	const std::vector<std::pair<std::string, std::filesystem::path>>& files,
	const std::filesystem::path& out);

void savePluginHashes(const std::filesystem::path& out, const std::vector<PluginFileHash>& files);

}
