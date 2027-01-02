#pragma once
// Seasons of Skyrim (`po3_SeasonsOfSkyrim.dll`) integration for EasyLod.
//
// Reads `SKSE\Plugins\po3_SeasonsOfSkyrim.ini` and `Seasons\*.ini` (`*_WIN.ini`, `*_SPR.ini`,
// `*_SUM.ini`, `*_AUT.ini`, `MainFormSwap_WIN.ini`, `*_SNOW.ini`, `*_NOSNOW.ini`), skipping
// `Serialization.ini` (which Seasons of Skyrim rewrites on every save game).
//
// When Seasons of Skyrim is not installed (`po3_SeasonsOfSkyrim.dll` and `.ini` both absent),
// everything stays disabled with near-zero overhead.

#include "esp/LoadOrder.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"
#include "world/TerrainLayers.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::lod {

enum class SeasonId : uint8_t {
	Default = 0,
	Winter = 1,
	Spring = 2,
	Summer = 3,
	Autumn = 4,
};

inline constexpr std::array<SeasonId, 4> kAllSeasons{
	SeasonId::Winter, SeasonId::Spring, SeasonId::Summer, SeasonId::Autumn
};

// Uppercase 3-letter suffix matching SeasonsOfSkyrim::CheckLODExists() (case-sensitive!):
// "" for Default, "WIN" / "SPR" / "SUM" / "AUT" for seasonal passes.
std::string_view seasonSuffix(SeasonId s);
// Human-readable name: "Default", "Winter", "Spring", "Summer", "Autumn".
std::string_view seasonName(SeasonId s);
// File-name insert before extension: "" for Default, ".WIN" / ".SPR" / ".SUM" / ".AUT".
std::string seasonFileSuffix(SeasonId s);

struct SeasonFileHash {
	std::string file;
	uint64_t stamp = 0;
	uint64_t content = 0;
	std::vector<std::string> worldspaces;  // lowercased [Worldspaces] entries from this INI
};

struct SeasonsKeyResult {
	bool detected = false;  // po3_SeasonsOfSkyrim.dll or po3_SeasonsOfSkyrim.ini present
	bool enabled = false;   // detected && CLI flag on && Season Type != 0
	uint32_t seasonType = 0;
	uint64_t key = 0;       // 0 when disabled
	std::unordered_set<std::string> affectedWorlds;  // lowercased worlds enabled by any active season
	std::vector<SeasonFileHash> files;
	std::vector<std::string> changedFiles;
	bool cacheStale = false;

	// Per-world Seasons key: `key` for worlds listed in any active season's [Worldspaces],
	// 0 for non-seasonal worlds (so Seasons INI edits never recheck non-seasonal worlds).
	uint64_t keyForWorld(std::string_view worldEditorId) const;
};

// Content-hashed fingerprint of Seasons of Skyrim settings and Data\Seasons\*.ini swap/snow
// configs (excluding Serialization.ini), memoized in `out\lodlite\seasons.hashes`.
SeasonsKeyResult seasonsKeyWithCache(const vfs::AssetSource& assets, const std::filesystem::path& out, bool allowSeasons = true);
void saveSeasonHashes(const std::filesystem::path& out, const SeasonsKeyResult& res);

struct SeasonConfig {
	SeasonId id = SeasonId::Default;
	bool activeByCalendar = false;  // enabled by Season Type / month mapping
	bool swapActivators = true;
	bool swapFurniture = true;
	bool swapMovableStatics = true;
	bool swapStatics = true;
	bool swapTrees = true;
	bool swapFlora = true;
	bool swapTerrainLod = true;
	bool swapObjectLod = true;
	bool swapTreeLod = true;
	std::unordered_set<std::string> validWorldspaces;  // lowercased world EditorIDs

	// Runtime FormID maps (orig -> swap).
	std::unordered_map<uint32_t, uint32_t> ltexSwaps;
	std::unordered_map<uint32_t, uint32_t> statSwaps;
	std::unordered_map<uint32_t, uint32_t> treeSwaps;
	std::unordered_map<uint32_t, uint32_t> actiSwaps;
	std::unordered_map<uint32_t, uint32_t> furnSwaps;
	std::unordered_map<uint32_t, uint32_t> msttSwaps;
	std::unordered_map<uint32_t, uint32_t> florSwaps;

	bool hasAnySwaps() const;
	uint32_t swapBase(uint32_t baseId, world::BaseKind kind) const;
};

// Loaded Seasons of Skyrim swap tables and Winter dynamic snow rules.
struct SeasonsData {
	bool enabled = false;
	uint32_t seasonType = 0;  // 0=off, 1=WIN, 2=SPR, 3=SUM, 4=AUT, 5=seasonal
	bool winterSnowAvailable = false;  // SnowOverSkyrim.esp / SOS_WIN_SnowMaterialObjectSP present
	bool synthesizedWinterAuto = false;  // true if MainFormSwap_WIN.ini was absent and synthesized
	size_t swapFilesRead = 0;
	size_t snowFilesRead = 0;

	// Indexed by static_cast<size_t>(SeasonId) (1..4).
	std::array<SeasonConfig, 5> seasons;

	// Snow shader blacklist (REFR and BaseObject FormIDs from *_SNOW.ini / *_NOSNOW.ini).
	std::unordered_set<uint32_t> snowBlacklist;
	// MATO FormIDs identified as snow or ice shaders (never receive dynamic winter snow).
	std::unordered_set<uint32_t> snowMaterials;
	std::unordered_set<uint32_t> iceMaterials;

	// Canonical FormKeys / EDID hashes referenced by Seasons configs (for PluginKey tracking).
	std::vector<uint64_t> extraBaseKeys;
	std::vector<uint64_t> extraBaseEdids;
	std::vector<uint64_t> extraLtexKeys;
	std::vector<uint64_t> extraLtexEdids;

	// Active seasons to generate for this worldspace (ordered WIN, SPR, SUM, AUT).
	std::vector<SeasonId> activeSeasonsForWorld(std::string_view worldEditorId) const;
	// True when season `s` is enabled and has swaps (or winter snow) for `worldEditorId`.
	bool worldHasSeason(SeasonId s, std::string_view worldEditorId) const;
	const SeasonConfig& get(SeasonId s) const { return seasons[static_cast<size_t>(s)]; }

	// Exact port of SeasonsOfSkyrim SnowSwap::Manager::CanApplySnowShader for object LOD
	// (`forObjectLod = true`: STAT only) or runtime clones (`forObjectLod = false`: STAT/MSTT/CONT).
	bool wantsWinterSnow(uint32_t refId, uint32_t baseId, const world::BaseObject& base,
		bool refWasSwapped, bool forObjectLod) const;
};

// Loads all Seasons of Skyrim configs and resolves FormIDs against `model` and `lo`.
SeasonsData loadSeasonsData(const world::WorldModel& model, const esp::LoadOrder& lo,
	const vfs::AssetSource& assets, bool allowSeasons = true);

// What the Seasons of Skyrim configs do to one world's LOD: its active seasons, the swaps of the
// bases it places (merged children too) and of the land textures it paints (layers; null: no
// terrain LOD), and the winter snow rules. 0 when no season is active there. Seasons of Skyrim rewrites MainFormSwap_WIN.ini after every load
// order change; worlds that place none of the objects that differ keep their outcome.
uint64_t seasonsOutcome(const SeasonsData& seasons, const world::WorldModel& model, uint32_t worldId, const world::TerrainLayers* layers);

// Applies one season's base-object swaps in-place to a worldspace (and its merged children),
// recording every swapped ref FormID so Winter dynamic snow skips swapped refs, and restores all
// original bases on destruction.
class ScopedSeasonRefs {
public:
	ScopedSeasonRefs(world::WorldModel& model, uint32_t worldId, const SeasonConfig& season);
	~ScopedSeasonRefs();

	ScopedSeasonRefs(const ScopedSeasonRefs&) = delete;
	ScopedSeasonRefs& operator=(const ScopedSeasonRefs&) = delete;

	const std::unordered_set<uint32_t>& swappedRefs() const { return swappedRefs_; }
	size_t swapCount() const { return saved_.size(); }

private:
	struct Saved {
		world::Placement* placement = nullptr;
		uint32_t origBase = 0;
	};
	std::vector<Saved> saved_;
	std::unordered_set<uint32_t> swappedRefs_;
};

// Per-world Winter dynamic snow overlay passed into CoverIndex / ObjectChunk / MidRing / DynamicLod.
struct WinterSnowContext {
	const SeasonsData* seasons = nullptr;
	const std::unordered_set<uint32_t>* swappedRefs = nullptr;

	bool wantsObjectLodSnow(uint32_t refId, uint32_t baseId, const world::BaseObject& base) const
	{
		if (!seasons || !seasons->winterSnowAvailable)
			return false;
		const bool swapped = swappedRefs && swappedRefs->contains(refId);
		return seasons->wantsWinterSnow(refId, baseId, base, swapped, true);
	}

	bool wantsCloneSnow(uint32_t refId, uint32_t baseId, const world::BaseObject& base) const
	{
		if (!seasons || !seasons->winterSnowAvailable)
			return false;
		const bool swapped = swappedRefs && swappedRefs->contains(refId);
		return seasons->wantsWinterSnow(refId, baseId, base, swapped, false);
	}
};

}
