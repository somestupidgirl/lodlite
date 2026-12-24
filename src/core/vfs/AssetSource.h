#pragma once
// Data-relative file access ("meshes\\lod\\x.nif"), as the game resolves it.
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lodlite::vfs {

// Lower-case, backslash-separated, no leading "data\\" or separator.
std::string normalizePath(std::string_view path);

class AssetSource {
public:
	virtual ~AssetSource() = default;
	virtual std::optional<std::vector<uint8_t>> read(std::string_view dataPath) const = 0;
	// Where the winning copy lives (for reports): a folder or archive name.
	virtual std::string origin(std::string_view dataPath) const = 0;
	// File name of the winning copy in its own upper and lower case, for order that depends on it
	// (paths here are lower case). Default: the name as in the normalized path.
	virtual std::string fileName(std::string_view dataPath) const
	{
		const std::string p = normalizePath(dataPath);
		return p.substr(p.find_last_of('\\') + 1);
	}
	// Every file under a Data-relative folder (normalized), loose and archived, each once.
	virtual void listFiles(std::string_view folder, const std::function<void(const std::string&)>& fn) const = 0;
	// Identity of the winning copy without reading it: changes when another copy wins or the
	// file itself changes (size, time). 0 when the file does not exist.
	virtual uint64_t stamp(std::string_view dataPath) const = 0;
	// Rank of the mod or archive the winning copy comes from: 0 is the highest priority, loose
	// files before archives; UINT32_MAX when the file does not exist. Default: 0 for every file.
	virtual uint32_t priority(std::string_view dataPath) const { return stamp(dataPath) ? 0 : UINT32_MAX; }
	// The mod the winning copy comes from, as the mod manager names it; an archived file belongs
	// to the mod that holds its archive. rank: 0 is the mod of highest priority. None for the
	// game's own files, overwrite, or a source without mods. Default: none.
	struct Mod {
		std::string name;
		uint32_t rank = 0;
	};
	virtual std::optional<Mod> mod(std::string_view /*dataPath*/) const { return std::nullopt; }
	// Identity of every file below these Data folders ("meshes", "textures"), loose copies in
	// priority order and the archives, leaving out paths below the 'except' prefixes: changes when
	// any such file is added, removed or changed, or another copy wins. Cheap enough to take at
	// every start, to learn whether anything a build read has changed.
	virtual uint64_t fingerprint(const std::vector<std::string>& folders, const std::vector<std::string>& except) const = 0;
	// Narrow discovery fingerprint covering only assets that can introduce a newly discovered LOD
	// input (all BSA archives, dyndolod\, lodsettings\, loose *_lod*.nif / meshes\dyndolod\*.nif,
	// loose textures\lod\*.dds / *noalpha.dds). Paired with per-world recorded asset dependencies
	// so unrelated runtime files (shader caches, flowmaps, UI, screenshots, character mods) do not
	// trigger false rebuilds.
	virtual uint64_t lodDiscoveryFingerprint() const { return 0; }
	// Identity of every copy of a file (stamp: the winner's only): changes when any copy is added,
	// removed or changed. 0 when the file does not exist. Default: the winner's stamp.
	virtual uint64_t copiesStamp(std::string_view dataPath) const { return stamp(dataPath); }
	// Every copy of a file, winner first, then the copies it overrides. Default: the winner only.
	virtual void forEachCopy(std::string_view dataPath, const std::function<void(const std::vector<uint8_t>&)>& fn) const
	{
		if (auto b = read(dataPath))
			fn(*b);
	}
};

}
