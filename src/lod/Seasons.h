#pragma once
// Seasons of Skyrim (powerofthree's SKSE plugin): seasonal LOD.
//
// In game the plugin swaps base objects and landscape textures per season in the worldspaces it
// lists, and loads LOD from seasonal file names, the suffix before the extension:
//   meshes\terrain\<w>\<w>.<level>.<x>.<y>.WIN.btr, textures\terrain\<w>\<w>.<level>.<x>.<y>.WIN.dds / .WIN_n.dds,
//   meshes\terrain\<w>\objects\<w>.<level>.<x>.<y>.WIN.bto, meshes\terrain\<w>\trees\<w>.WIN.lst (and .btt),
// with WIN, SPR, SUM or AUT. It switches each kind (terrain, objects, trees) over for a season when
// it finds a loose file of that season in Tamriel's folder (or Tamriel.4.0.0.<S>.<ext> in an
// archive), and then for every listed worldspace at once: a listed world without its seasonal
// files draws no LOD of that kind in that season. So lodlite builds every season the game can show
// for every listed world it builds, objects and terrain together.
//
// Read through the VFS, no plugin parsed (readSeasonsConfig), so the whole-build check stays cheap:
//   SKSE\Plugins\po3_SeasonsOfSkyrim.dll: installed or not.
//   SKSE\Plugins\po3_SeasonsOfSkyrim.ini: [Settings] Season Type (0 off, 1-4 permanent winter,
//     spring, summer, autumn, 5 by month) and the twelve month keys; per season ([Winter], [Spring],
//     [Summer], [Autumn]) Worldspaces (editor IDs, |-separated) and the true/false switches
//     Activators, Furniture, Movable Statics, Statics, Trees, Flora, Object LOD, Terrain LOD, Tree LOD;
//     [Winter] Ignore auto generated WIN formswap and Skip ... for the generated file.
//   Seasons\*_WIN.ini, *_SPR.ini, *_SUM.ini, *_AUT.ini (case-sensitive name order, later files win): [Worldspaces]
//     editor IDs as keys; [LandTextures] [Activators] [Furniture] [MovableStatics] [Statics] [Trees]
//     [Flora]: "original|replacement" lines, each "0xID~Plugin.esp" or an editor ID.
//     Seasons\MainFormSwap_WIN.ini is the one the plugin generates in game (snow variants); it is read before
//     the others, so they override it.
// The swaps themselves need the world model (resolveSeasonSwaps).
#include "esp/LoadOrder.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"

#include <array>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lodlite::lod {

// The plugin's file suffixes, in its season order (SEASON_TYPE 1-4).
inline constexpr std::array<std::string_view, 4> kSeasonSuffixes{"WIN", "SPR", "SUM", "AUT"};

// Data-relative stem of a world's seasonal outputs in lodlite's own files (manifests, atlases):
// "Tamriel" + "WIN" -> "Tamriel.WIN"; no season: the world.
std::string seasonalName(std::string_view world, std::string_view season);

struct SeasonConfig {
	std::string suffix;  // WIN, SPR, SUM, AUT
	std::string name;    // Winter, Spring, Summer, Autumn: its section in the settings
	std::vector<std::string> swapFiles;  // Seasons\*_<suffix>.ini, the order they are read in
	std::set<std::string> worlds;        // lower-case editor IDs it swaps in
	bool objectLod = true, terrainLod = true, treeLod = true;
	bool activators = true, furniture = true, movableStatics = true, statics = true, trees = true, flora = true;
	// The generated Seasons\MainFormSwap_WIN.ini: left out, or some of its sections ([Winter] Skip ...).
	bool ignoreGenerated = false;
	bool skipLandTextures = false, skipActivators = false, skipFurniture = false, skipMovableStatics = false, skipStatics = false, skipTrees = false;

	bool appliesTo(std::string_view world) const;
};

struct SeasonsConfig {
	bool installed = false;  // po3_SeasonsOfSkyrim.dll in SKSE\Plugins
	int seasonType = 5;
	// The seasons the game can show that have swap files and seasonal LOD switched on (Object LOD or
	// Terrain LOD): the ones lodlite builds.
	std::vector<SeasonConfig> seasons;
	std::vector<std::string> notes;  // what was left out and why, for the log

	// The seasons built for this world (it is listed in them).
	std::vector<const SeasonConfig*> forWorld(std::string_view world) const;
};

// enabled false: as if the plugin were not installed (lodlite's --seasons 0).
SeasonsConfig readSeasonsConfig(const vfs::AssetSource& assets, bool enabled = true);

// What the seasons add to the whole-build key (lod::worldLodSharedKey): 0 when none is built, so
// keys of setups without the plugin stay as they were.
uint64_t seasonsKey(const SeasonsConfig& cfg, const vfs::AssetSource& assets);

// A season's swaps resolved against the load order (runtime FormIDs).
struct SeasonSwaps {
	std::unordered_map<uint32_t, uint32_t> bases;         // base object -> base object
	std::unordered_map<uint32_t, uint32_t> landTextures;  // LTEX -> LTEX
	size_t lines = 0;         // swap lines read
	size_t unresolved = 0;    // a side names a form that is not loaded (or an LTEX by editor ID)
	// The sides of those, for LodFormExtras (a plugin added later may bring them): FormKeys, hashes
	// of lower-case editor IDs, LTEX FormKeys.
	std::vector<uint64_t> missingBases, missingBaseEdids, missingLand;
	size_t wrongSection = 0;  // the original is not of its section's record type, or a section switched off
};
SeasonSwaps resolveSeasonSwaps(const SeasonConfig& season, const world::WorldModel& model, const esp::LoadOrder& lo, const vfs::AssetSource& assets);

// Swaps the bases of the refs in these worlds that the season lists, in place; the returned list
// puts them back (undoSeasonSwaps).
using SeasonSwapUndo = std::vector<std::pair<world::Placement*, uint32_t>>;
SeasonSwapUndo applySeasonSwaps(world::WorldModel& model, const std::vector<uint32_t>& worldIds, const SeasonConfig& season, const SeasonSwaps& swaps);
void undoSeasonSwaps(SeasonSwapUndo& undo);

}
