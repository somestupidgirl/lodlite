#pragma once
// Content-hashed, FormKey-resolved, conflict-only LOD plugin fingerprint.
//
// Reads lodlite\lod.forms (exact FormKeys used by exterior worlds after the last build) and
// lodlite\plugins.cache (per-plugin parsed LOD entries memoized by file stamp) so:
//   - Non-LOD plugins (armor, weapon, spell, UI, MCM, follower, interior, dialogue mods — even
//     with QUST VMAD/ALFR scripts, new STAT/CONT/LIGH/TXST records, or exterior ACHR/NAVM edits)
//     contribute nothing to the key.
//   - Re-running PGPatcher / Bashed Patch / Synthesis for armor/interior mods leaves used exterior
//     record hashes unchanged (FormIDs are resolved to canonical FormKeys; MAST lists are not hashed).
//   - Reordering non-conflicting plugins (e.g. via LOOT) produces the exact same winning hashes.
//   - Worldspace-specific edits invalidate only their own worldspace (and merged parent world).
#include "BosSwaps.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lodlite::lod {

inline constexpr uint32_t kGlobalFormGroup = UINT32_MAX;
inline constexpr uint32_t kNewWorldFormGroup = UINT32_MAX - 1;

struct LodForms {
	uint64_t hash = 0;
	std::vector<std::string> groups;                    // lowercased effective LOD world EditorIDs
	std::vector<std::pair<uint64_t, uint32_t>> worlds;  // sorted worldFormKey -> groupIdx
	std::vector<std::pair<uint64_t, uint32_t>> refs;    // sorted exterior REFR FormKey -> groupIdx
	std::vector<std::pair<uint64_t, uint32_t>> bases;   // sorted used Base FormKey -> groupIdx or kGlobalFormGroup
	std::vector<std::pair<uint64_t, uint32_t>> txsts;   // sorted used TXST FormKey -> groupIdx or kGlobalFormGroup
	std::vector<std::pair<uint64_t, uint32_t>> matos;   // sorted used MATO FormKey -> groupIdx or kGlobalFormGroup
	std::vector<std::pair<uint64_t, uint32_t>> ltexs;   // sorted used LTEX FormKey -> groupIdx or kGlobalFormGroup
	std::vector<std::pair<uint64_t, uint32_t>> lctns;   // sorted used LCTN FormKey -> groupIdx or kGlobalFormGroup
	std::vector<uint64_t> bosEdids;                     // sorted lowercased EDID hashes of unresolved BOS base targets
	std::vector<uint64_t> bosRegions;                   // sorted REGN FormKeys referenced by BOS [Forms|<Region>] filters
};

// Forms the outputs depend on that no placed ref names: what the seasons' swaps (Seasons) put there.
struct LodFormExtras {
	std::vector<std::pair<uint32_t, uint32_t>> baseSwaps;  // runtime FormIDs: base -> the base shown instead
	std::vector<uint64_t> baseKeys, baseEdids, landKeys;   // named, but not loaded: FormKeys, hashes of lower-case editor IDs, LTEX FormKeys
};

// Extracts exact FormKey dependency sets from a built WorldModel (after BOS swaps).
LodForms buildLodForms(const world::WorldModel& model, const BosStats* bos = nullptr, const LodFormExtras* extras = nullptr);
void saveLodForms(const std::filesystem::path& out, const LodForms& forms);
std::optional<LodForms> loadLodForms(const std::filesystem::path& out);

struct PluginRecordEntry {
	uint64_t key = 0;
	uint64_t hash = 0;
	uint32_t group = kGlobalFormGroup;
	uint8_t mode = 0;  // 0: last-wins, 1: ordered chain (BaseObject earlierModels)
};

struct PluginCacheEntry {
	std::string plugin;
	uint64_t stamp = 0;
	bool isMaster = false;
	bool isLight = false;
	uint64_t mastersStateHash = 0;                          // hash of each master's (loaded, light) state
	std::vector<uint64_t> masterHashes;                     // FNV hashes of lowercased master names
	std::vector<std::pair<uint32_t, uint64_t>> ownHashes;   // per group: hash of brand-new own records
	std::vector<PluginRecordEntry> records;                 // conflict-tracked records
	std::vector<std::pair<uint32_t, uint64_t>> rnamHashes;  // per group: unordered WRLD RNAM entries
	std::vector<std::pair<uint32_t, uint64_t>> qustRefs;    // per group: matched exterior QUST ref keys
};

struct PluginKeyResult {
	uint64_t key = 0;        // combined key across all worlds (for lodWorldsKey and fallback)
	uint64_t formsHash = 0;  // LodForms::hash used to compute this result (0 if no lod.forms yet)
	uint64_t globalKey = 0;
	std::unordered_map<std::string, uint64_t> worldKeys;
	std::unordered_map<std::string, std::vector<std::string>> changedByWorld;
	std::vector<std::string> changedPlugins;
	std::vector<PluginCacheEntry> cache;
	bool cacheStale = false;

	// Per-world plugin key (falls back to global-only key for unknown worlds).
	uint64_t keyForWorld(std::string_view worldEditorId) const;
	const std::vector<std::string>& changedForWorld(std::string_view worldEditorId) const;
};

PluginKeyResult pluginLodKeyWithCache(const vfs::AssetSource& assets,
	const std::vector<std::pair<std::string, std::filesystem::path>>& files,
	const std::filesystem::path& out);

void savePluginHashes(const std::filesystem::path& out, const PluginKeyResult& result);

}
