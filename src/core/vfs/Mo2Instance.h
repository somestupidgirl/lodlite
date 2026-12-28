#pragma once
// Offline view of an MO2 instance: the files the game would see through MO2's
// virtual file system, for running the core outside the game. In game the
// engine's own file access replaces this.
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lodlite::vfs {

// Explicit paths supplied by MO2 (or CLI flags) for global/non-portable instances, custom
// directories, and non-profile-local Skyrim.ini. Any non-empty field overrides ModOrganizer.ini.
struct Mo2Overrides {
	std::filesystem::path gameDir;
	std::filesystem::path dataDir;
	std::filesystem::path modsDir;
	std::filesystem::path overwriteDir;
	std::filesystem::path profileDir;
	std::filesystem::path skyrimIni;
};

class Mo2Instance {
public:
	// profile: empty uses the instance's selected profile. skipMod: true for enabled mod folders left
	// out of the search order (a generator's own outputs, which must never be its inputs).
	static Mo2Instance open(const std::filesystem::path& instanceDir, std::string profile = {},
		const std::function<bool(const std::filesystem::path&)>& skipMod = {}, const Mo2Overrides& overrides = {});

	const std::string& profile() const { return profile_; }
	const std::filesystem::path& dataDir() const { return dataDir_; }

	// Winning file for a Data-relative path (overwrite, then mods by priority, then Data).
	// Top-level names (plugins, archives) come from an index of each search folder's top level
	// taken at open(); a path below a folder is looked up folder by folder.
	std::optional<std::filesystem::path> resolve(const std::filesystem::path& relative) const;

	// Active plugins in load order, with their winning paths. Missing files are reported.
	std::vector<std::pair<std::string, std::filesystem::path>> plugins(std::vector<std::string>* problems = nullptr) const;
	// The plugins the game loads first without a plugins.txt entry (Skyrim.esm ... Dragonborn.esm).
	static std::span<const char* const> implicitPlugins();
	// Sheson's terrain LOD generation plugin when it is installed but not active:
	// SSE-Terrain-Tamriel-Extend.esm, else SSE-Terrain-Tamriel.esm; none while either is active.
	// xLODGen users enable it only while generating; lodlite reads it for terrain alone
	// (esp::LoadOrder::addTerrainOnly), so it can stay disabled in game.
	std::optional<std::pair<std::string, std::filesystem::path>> terrainOnlyPlugin() const;

	// sResourceArchiveList + sResourceArchiveList2 from the profile's base INI (Skyrim.ini /
	// Enderal.ini), its sibling *Custom.ini, and each active plugin's <stem>.ini, in order.
	std::vector<std::string> iniArchives(const std::vector<std::string>& pluginsInOrder = {}) const;
	// A setting of the profile's base INI / *Custom.ini ([section] key=value, trimmed); empty when not set.
	std::string iniSetting(std::string_view section, std::string_view key) const;

	// Enabled mod folders, highest priority first, then overwrite at the front.
	const std::vector<std::filesystem::path>& searchOrder() const { return searchOrder_; }

	// Programs registered in MO2 ([customExecutables] binary=...), e.g. to find TexGen's rule files.
	const std::vector<std::filesystem::path>& executables() const { return executables_; }

private:
	std::string profile_;
	std::filesystem::path gameDir_, dataDir_, profileDir_, skyrimIni_;
	std::vector<std::filesystem::path> searchOrder_;  // overwrite, mods high->low, Data
	std::vector<std::filesystem::path> executables_;
	// Lower-case top-level file name -> first search folder holding it. Looking each plugin and
	// archive name up folder by folder took 1800 folders x 2700 names, about 19 s per start.
	std::unordered_map<std::string, size_t> rootFiles_;
};

}
