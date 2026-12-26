#pragma once
// Which worldspaces get LOD from lodlite: those the engine draws LOD for, minus those whose own
// LOD lodlite cannot rebuild.
// - The engine loads a world's LOD only when Data\LODSettings\<world>.lod exists (loose or in
//   an archive).
// - A child world that takes its LOD from its parent (WRLD PNAM, world::kParentUseLod:
//   WhiterunWorld, Dragonsreach) is drawn through the parent's chunks (mergedChildren).
// - A mod's own object LOD whose level-4 chunks lie over cells where no plugin places anything
//   (at least 16 of them, and more than half) holds LOD-only content (Beyond Skyrim ships
//   distant Cyrodiil this way, BSHeartland): built from the load order, ours would erase it, so
//   the world keeps its own.
#include "vfs/AssetSource.h"
#include "world/Model.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lodlite::lod {

struct LodWorldSelection {
	std::vector<std::string> worlds;   // editor IDs, in FormID order
	std::vector<std::string> skipped;  // LODSettings files or worlds left out, and why
	std::vector<std::string> notes;    // worlds whose own object LOD lodlite's replaces
};
// assets: without lodlite's own outputs (LodOutput: openInputs), so a mod's LOD is never hidden by ours.
// excludeWorlds: lower-case editor IDs the user chose to skip.
LodWorldSelection lodWorlds(const world::WorldModel& model, const vfs::AssetSource& assets,
	std::span<const std::string> excludeWorlds = {});

// The selection depends on the plugins, the LODSettings files and the object LOD files of other
// mods (plus any user-excluded worldspaces). It is kept in lodlite\worlds with the key it was made
// from, so a start with nothing changed knows its worlds without building the world model.
uint64_t lodWorldsKey(const vfs::AssetSource& assets, const std::vector<std::string>& plugins,
	std::optional<uint64_t> pluginsKey = std::nullopt, std::span<const std::string> excludeWorlds = {});
std::optional<std::vector<std::string>> cachedLodWorlds(const std::filesystem::path& out, uint64_t key);
std::vector<std::string> previousLodWorlds(const std::filesystem::path& out);  // the last saved list, whatever its key
void saveLodWorlds(const std::filesystem::path& out, uint64_t key, const std::vector<std::string>& worlds);
std::string lodWorldsPath();  // lodlite\worlds
}
