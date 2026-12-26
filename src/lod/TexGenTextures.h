#pragma once
// LOD textures built from TexGen's rules (TexGenRules) out of the textures the load order shows
// now, so stitched LOD textures follow texture replacers and PBR packs without running TexGen.
// When the full models show a source's Community Shaders PBR version (textures\pbr\...), the
// tile is cut from that, lifted by the same 1/gamma as the PBR albedo copies (LodMaterials):
// a LOD texture stitched from the stock texture is visibly darker and bluer than the PBR model.
#include "TexGenRules.h"

#include <filesystem>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace lodlite::render {
class Gpu;
}

namespace lodlite::lod {

struct PbrLodTone;

struct TexGenTexture {
	std::string dest;  // the rule's LOD texture (normalized Data path)
	bool pbr = false;  // cut from textures\pbr\ sources where they exist
	auto operator<=>(const TexGenTexture&) const = default;
};

// textures\lod\x.dds -> textures\lodlite\texgen[\pbr]\lod\x.dds (and its _n.dds): lodlite's
// copy, so TexGen output (or none) can stay installed with no priority games.
std::string texGenTexturePath(const TexGenTexture& t);
std::string texGenNormalPath(const TexGenTexture& t);

// Every colour source of the rule exists (normal maps fall back to flat): safe to point LOD at it.
bool texGenBuildable(const TexGenRule& rule, const TexGenRules& rules, const vfs::AssetSource& assets);

struct TexGenTextureStats {
	size_t written = 0, unchanged = 0, failed = 0;
	std::vector<std::string> failedPaths;
	std::unordered_set<std::string> ready;  // generated paths (lower textures\lodlite\texgen\...) present on disk
};

// Pixels per rule unit of a stitched texture (TexGen's default).
inline constexpr uint32_t kTexGenBaseSize = 256;

// Writes these textures below 'out', baseSize pixels per rule unit, at most maxSize on a side.
// Incremental like the PBR copies: <out>\lodlite\texgen.manifest keeps a key of each texture's
// rule and source stamps, and every texture an earlier run listed is re-checked.
// A texture whose rule is gone or failed keeps its manifest line (removeUnusedTexGenTextures deletes it).
TexGenTextureStats writeTexGenTextures(const std::set<TexGenTexture>& wanted, const TexGenRules& rules, const vfs::AssetSource& assets,
	const std::filesystem::path& out, render::Gpu* gpu, const PbrLodTone& tone, uint32_t baseSize = kTexGenBaseSize, uint32_t maxSize = 1024);
// Every texture the manifest lists is in place (true when there is no manifest: nothing written yet).
bool texGenTexturesPresent(const std::filesystem::path& out, const PbrLodTone& tone, uint32_t baseSize = kTexGenBaseSize, uint32_t maxSize = 1024);
// Deletes the listed textures whose path (texGenTexturePath, lower case) is not in inUse; returns how many.
size_t removeUnusedTexGenTextures(const std::filesystem::path& out, const std::set<std::string>& inUse);

}
