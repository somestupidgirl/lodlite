#pragma once
// Seasons of Skyrim (powerofthree): the season it shows now, so the mid ring, the stand-ins and
// dynamic LOD use the lists lodlite_cli built from that season's swaps (Data\lodlite\<world>.<SUFFIX>.ring,
// .standins, .dynamic and meshes\lodlite\standins\<world>.<SUFFIX>\; src/lod/Seasons.h on the CLI side).
//
// The season is the one Seasons of Skyrim's exported GetCurrentSeason returns, so a season override
// (its SetSeasonOverride, Papyrus or a save) counts. A version without that export: worked out as
// Seasons of Skyrim does, without overrides, from Data\SKSE\Plugins\po3_SeasonsOfSkyrim.ini:
// [Settings] Season Type 0 (off), 1-4 (always that season), 5 (by month: the month keys, with the
// plugin's defaults). Nothing seasonal happens unless po3_SeasonsOfSkyrim.dll is in Data\SKSE\Plugins.

#include <string>
#include <string_view>

namespace lodlite::lod
{
	// "WIN", "SPR", "SUM" or "AUT"; empty when Seasons of Skyrim is not installed or is off, or the
	// calendar is not there yet. Any thread.
	std::string_view CurrentSeason();

	// The name a world's list (and the files it names) goes by now: "<world>.<SUFFIX>" when the current
	// season has Data\lodlite\<world>.<SUFFIX>.<a_ext>, else "<world>". Any thread.
	std::string SeasonalListName(std::string_view a_world, std::string_view a_ext);
}
