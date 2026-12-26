#pragma once
// Runtime dynamic, animated, and night-glow LOD driven by `Data\lodlite\<world>.dynamic`.
//
// Reads the offline-classified list of worldstate-switched refs (enable parents, quest aliases,
// script-targeted refs), animated/effect landmarks (windmills, waterwheels, waterfalls, ships,
// fires), and night-glow window overlays (*glow_lod*.nif). Clones models asynchronously on the
// shared Havok CloneLoader thread, attaches them under TES::objRoot (splitting animated nodes onto
// a selective-update branch so Skyrim's own scene update ticks their NiTimeControllers natively),
// and toggles visibility live from worldstate, game hour, distance, and loaded-cell state.

namespace lodlite::lod
{
	void InstallDynamicLod();
	void NotifyDynamicLodSaveLoaded();
	void SetDynamicLodMapOpen(bool a_open);
}
