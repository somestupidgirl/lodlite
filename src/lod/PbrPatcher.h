#pragma once
// The TruePBR patcher of PGLite (PGPatcher's in-game build, Nexus 195287). When the game loads a
// mesh, PGLite gives its shapes the textures\pbr\ textures that the PBRNifPatcher\*.json configs
// name, in memory only: the files keep the original paths. LOD built from those files has to
// apply the same rules to show what the game shows.
//
// A port of PGLib's matching (PatcherMeshShaderTruePBR: texture / match_diffuse / match_normal
// path suffixes, path_contains, matchN, nif_filter, rename, lock_*, emissive / parallax /
// cubemap / coat / fuzz / subsurface slots, slotN, delete, every new slot must exist) and of
// PGPatcher's choice between the matches of one shape (PGPatcher::sortMatches): each config,
// and the shape's own diffuse and normal (its Default patcher, which changes nothing), ranked by
// the mod their file comes from, in MO2 order (mo2useloosefileorder) or PGPatcher's own; mods
// disabled in PGLite's mod rules (modrules.json) are skipped. Not ported: what LOD does not
// read (shader flags, smooth_angle normals, auto_uv), and the parallax / complex material
// patchers, which can also win a shape for their mod.
#include "Nif.h"

#include "vfs/AssetSource.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lodlite::lod {

class PbrPatcher {
public:
	// Null when PGLite is not installed (SKSE\Plugins\PGLite.dll) or its TruePBR patcher is off
	// (SKSE\Plugins\PGLite\settings.json). Reads no config yet.
	static std::unique_ptr<PbrPatcher> forPGLite(const vfs::AssetSource& assets);
	~PbrPatcher();

	// Identity of what apply() reads: PGLite and its settings, and every config (path, stamp,
	// owning mod, relative priority among PBR configs). Cheap: lists the files, parses none.
	uint64_t key() const { return key_; }
	// Relative position of a file's winning mod against the sorted PBR config mod priorities:
	// invariant to inserting/removing/moving unrelated non-PBR mods, changes only when this
	// file's mod crosses above or below a PBR config mod in MO2 priority.
	uint32_t textureBracket(std::string_view dataPath) const;

	enum class Result { Unchanged, Patched, Deleted };
	// One shape of the mesh at meshPath (meshes\...): its texture slots as PGLite leaves them.
	// lighting: the shape has a lighting shader (only those get PBR slots; any shape can be deleted).
	// Thread-safe; the first call parses the configs.
	// surface: set to the config's PBR values when the slots are patched.
	Result apply(std::array<std::string, 9>& slots, bool lighting, std::string_view meshPath, nif::Material::Pbr* surface = nullptr) const;
	// Every shape of a mesh; deleted shapes are removed. True when anything changed.
	bool apply(std::vector<nif::Mesh>& meshes, std::string_view meshPath) const;

	size_t configFiles() const { return configPaths_.size(); }
	size_t configs() const;  // config files parsed (after the first apply)
	size_t entries() const;

private:
	struct Config;
	struct Entry;
	struct Rules;
	explicit PbrPatcher(const vfs::AssetSource& assets);
	const Rules& rules() const;
	bool patchable(std::string_view meshPath) const;
	std::optional<int64_t> rankOf(const Rules& r, std::string_view file, bool shipsShader) const;

	const vfs::AssetSource& assets_;
	std::vector<std::string> configPaths_;  // PBRNifPatcher\*.json, sorted
	std::vector<uint32_t> configPriorities_;  // sorted unique winning priorities of PBR config mods
	std::vector<std::string> blocklist_, allowlist_;
	bool looseOrder_ = true;  // PGLite ranks mods in MO2 order, not PGPatcher's own
	uint64_t key_ = 0;
	mutable std::once_flag loaded_;
	mutable std::unique_ptr<Rules> rules_;
};

}
