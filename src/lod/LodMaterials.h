#pragma once
// LOD models dressed like their full models in the current load order. LOD resource mods ship
// models with the textures their author had (vanilla paths) and vertex colours baked for those;
// texture replacers and PBR packs change what the full model shows. So each LOD shape takes the
// textures of the full-model shape it stands for (same shape name, else same texture file
// name), and keeps its vertex colours only where that full shape has non-white ones. Checked
// against DynDOLOD's per-shape list for this modlist (reports/vcprobe_tamriel.tsv): 98.3% of
// 7749 shapes agree; the rest are all-white shapes, which look the same either way.
//
// PBR albedo (Community Shaders True PBR, textures\pbr\...) is stored sRGB-flagged and decodes to
// linear colour on sample; Skyrim's non-PBR LODObjects shader reads plain UNORM textures directly.
// To match Community Shaders' Color::Diffuse + Color::PBRLightingScale (Color.hlsli):
//   - CS default (LinearLighting off): TruePBR outputs 0.65 * LinearToSrgb(linear), so LOD copies
//     encode clamp(0.65 * LinearToSrgb(linear), 0, 1).
//   - CS LinearLighting on: LODObjects applies pow(c, colorGamma) * vanillaDiffuseColorMult, so
//     LOD copies encode clamp((linear / vanillaDiffuseColorMult)^(1 / colorGamma), 0, 1).
#include "Nif.h"
#include "TexGenTextures.h"
#include "util/Hash.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace lodlite::render {
class Gpu;
}

namespace lodlite::lod {

class PbrPatcher;

struct PbrLodTone {
	bool linearLighting = false;
	float pbrScale = 0.65f;
	float colorGamma = 1.8f;
	float diffuseMult = 1.0f;
	bool operator==(const PbrLodTone&) const = default;
};

// Detects Community Shaders' Linear Lighting mode from the VFS (SettingsDefault/SettingsUser/Overrides);
// defaults to CS's standard mode (linearLighting = false, pbrScale = 0.65).
PbrLodTone detectPbrLodTone(const vfs::AssetSource& assets);
// 8-bit linear PBR albedo -> plain-UNORM LOD albedo lookup table matching the active CS tone curve.
std::array<uint8_t, 256> pbrLodLut(const PbrLodTone& tone);
std::string pbrLodToneTag(const PbrLodTone& tone);
uint64_t pbrLodToneKey(const PbrLodTone& tone);

// The folder of the textures lodlite generates (PBR copies, stitched TexGen textures, atlases).
inline constexpr std::string_view kLodliteTextures = "textures\\lodlite\\";
// Made for LOD: a LOD folder or "lod" in the file name, and lodlite's stitched TexGen copies.
// lodlite's PBR copies (textures\lodlite\pbr\) are full-model textures.
bool isLodTexture(std::string_view dataPath);

// Normal map of LOD shapes whose model names none (an empty slot can crash the LOD shader):
// flat (0, 0, 1) in tangent space. The atlas paints an empty or unreadable normal the same.
inline constexpr std::string_view kFlatNormalTexture = "textures\\lodlite\\flat_n.dds";
inline constexpr std::array<uint8_t, 4> kFlatNormal{128, 128, 255, 0};
// Writes kFlatNormalTexture below out unless it is there as this build writes it (a damaged or
// older copy is replaced); true when written.
bool writeFlatNormalTexture(const std::filesystem::path& out);
// kFlatNormalTexture is below out as this build writes it.
bool flatNormalTexturePresent(const std::filesystem::path& out);

// A texture path as a NIF or TXST names it -> textures\... in lower case (empty stays empty).
std::string texturesPath(const std::string& p);

// textures\pbr\a\b.dds -> textures\lodlite\pbr\a\b.dds: where LOD finds the converted copy.
std::string pbrLodTexturePath(const std::string& pbrDiffuse);

// Non-atlased tiling LOD textures larger than this on either side are mip-sliced into
// textures\lodlite\tiling\<path> so 2K/4K/8K texture packs do not pull gigabytes of top mips
// into VRAM across distant LOD chunks.
inline constexpr uint32_t kMaxTilingLodTextureSize = 512;
// textures\a\b.dds -> textures\lodlite\tiling\a\b.dds.
std::string tilingLodTexturePath(const std::string& srcTexture);
// textures\a\b.dds -> textures\lodlite\tiling\opaque\a\b.dds (alpha forced to 255 for opaque
// non-atlased LOD shapes whose source texture carries low/zero alpha).
std::string opaqueTilingLodTexturePath(const std::string& srcTexture);

// One MODS entry of a base, resolved to its texture set's files: the game shows them on the full
// model's shape of that 3D name. diffuse empty: the set is not loaded or has no diffuse (ignored).
// The 3D index is not used: a swap applies to every full shape of that name.
struct TextureSwap {
	std::string shape;
	std::string diffuse, normal;  // textures\... (normal empty: the shape keeps its own)
};
// The base's swaps, one per MODS entry, in order.
std::vector<TextureSwap> textureSwaps(const world::WorldModel& m, const world::BaseObject& b);

class FullModelMaterials {
public:
	// texGen: TexGen's rules; LOD textures they stitch are rebuilt from the current textures (TexGenTextures).
	// pbr: PGLite's TruePBR rules, applied to full models as the game loads them (null: the files as they are).
	explicit FullModelMaterials(const vfs::AssetSource& assets, const TexGenRules* texGen = nullptr, const PbrPatcher* pbr = nullptr) :
		assets_(assets), texGen_(texGen), pbrPatcher_(pbr) {}

	// The LOD model's shapes with the full model's textures and vertex-colour rule applied.
	// fullModel: MODL path (with or without meshes\). swaps: the base's alternate textures
	// (swapsTaken). Thread-safe.
	std::vector<nif::Mesh> dress(const std::vector<nif::Mesh>& lod, const std::string& fullModel, std::span<const TextureSwap> swaps = {});
	// For each LOD shape, the swap it takes (index into swaps; -1: none): the one on the full shape
	// it stands for (same name and texture, else every full shape with its texture, all with the
	// same set). Only where that full shape shows the LOD shape's texture: a LOD shape with its own
	// texture (atlas, LOD texture) has UVs for that one, not for the set's. Thread-safe.
	std::vector<int> swapsTaken(const std::vector<nif::Mesh>& lod, const std::string& fullModel, std::span<const TextureSwap> swaps);
	// What dress() reads from these swaps on this full model (the files each one resolves to), for
	// chunk input hashes; 0 when there are none. Thread-safe.
	uint64_t swapsKey(const std::string& fullModel, std::span<const TextureSwap> swaps);
	// What dress() reads besides the LOD model and the full model: per LOD shape texture, whether a
	// TexGen rule can stitch it from the current textures and whether textures\pbr\ counterparts
	// exist. Chunk input hashes add it, so a texture or PBR mod added later rebuilds the chunks it
	// changes. Thread-safe.
	void hashInputs(Fnv& h, const std::vector<nif::Mesh>& lod) const;
	// What dress() reads from a full model: its shapes' names, textures and vertex-colour state,
	// after PGLite's rules (they change with configs the model file does not show). Thread-safe;
	// reads and keeps the model.
	uint64_t fullModelKey(const std::string& fullModel);

	// PBR albedo textures dressed shapes use (source paths); their LOD copies must exist. Only those
	// whose LOD texture path is in lodTextures (ChunkPlan::textures: a shape dressed and then left
	// out points at nothing); null: every one dressing gave.
	std::set<std::string> pbrSources(const std::set<std::string>* lodTextures = nullptr) const;
	// TexGen-rule LOD textures dressed shapes point at; they must be written (writeTexGenTextures).
	std::set<TexGenTexture> texGenTextures(const std::set<std::string>* lodTextures = nullptr) const;

private:
	struct FullShape {
		std::string name, diffuse, normal;
		bool colored = false;  // RGB vertex colours that are not all white
	};
	const std::vector<FullShape>* shapesOf(const std::string& fullModel);
	// The full shapes a LOD shape stands for: the one of its name, and those showing its texture.
	struct StandIn {
		const FullShape* byName = nullptr;
		std::vector<const FullShape*> byTexture;
		bool nameSameTexture = false;  // byName shows the LOD shape's texture (under any path)
	};
	static StandIn standIn(const nif::Mesh& lodShape, const std::vector<FullShape>& full);
	// The swap (index; -1: none) on the full shape(s) it stands for: byName when it shows the same
	// texture, else every byTexture shape, all with the same set.
	static int swapFor(const StandIn& s, std::span<const TextureSwap> swaps);
	static bool anyPbr(const std::vector<FullShape>* full);
	// A texture's textures\pbr\ counterpart and its normal (empty: none), when the counterpart exists.
	std::optional<std::pair<std::string, std::string>> pbrVersion(const std::string& diffuse) const;
	// The diffuse and normal a LOD shape taking this swap shows (normal empty: it keeps its own).
	std::pair<std::string, std::string> swapTextures(const TextureSwap& s, bool fullIsPbr) const;

	const vfs::AssetSource& assets_;
	const TexGenRules* texGen_;
	const PbrPatcher* pbrPatcher_;
	mutable std::mutex mutex_;
	std::map<std::string, std::optional<std::vector<FullShape>>> full_;  // node-based: entries never move
	std::set<std::string> pbr_;
	std::set<TexGenTexture> texGenUsed_;
};

struct PbrLodTextureStats {
	size_t written = 0, unchanged = 0, failed = 0;
	std::vector<std::string> failedPaths;
	std::unordered_set<std::string> ready;  // generated paths (lower textures\lodlite\pbr\...) present on disk
};

// Writes the LOD copies of these PBR albedo textures below 'out' (pbrLodTexturePath), at most
// maxSize on a side. Incremental: <out>\lodlite\pbrlod.manifest keeps each source's stamp;
// copies whose source is unchanged are kept, and every listed source is re-checked on each run,
// so a texture mod swapped later is picked up even when no chunk changed.
// A source whose stamp changed but whose bytes did not (a mod reinstalled) keeps its copy.
// A copy whose source is gone or failed keeps its manifest line (removeUnusedPbrLodTextures deletes it).
// Sources are read and converted on `threads` threads (0 = one per core).
PbrLodTextureStats writePbrLodTextures(const std::set<std::string>& sources, const vfs::AssetSource& assets, const std::filesystem::path& out,
	render::Gpu* gpu, unsigned threads, const PbrLodTone& tone = {}, uint32_t maxSize = 512);
// Every copy the manifest lists is in place (true when there is no manifest: nothing written yet).
bool pbrLodTexturesPresent(const std::filesystem::path& out, const PbrLodTone& tone = {}, uint32_t maxSize = 512);
// Deletes the listed copies whose LOD texture path (lower case) is not in inUse; returns how many.
size_t removeUnusedPbrLodTextures(const std::filesystem::path& out, const std::set<std::string>& inUse);

struct TilingLodTextureStats {
	size_t written = 0, unchanged = 0, failed = 0;
	size_t sliced = 0, reencoded = 0;
	std::vector<std::string> failedPaths;
	std::unordered_set<std::string> ready;  // source paths (lower textures\...) whose tiling copy is on disk
};

// Writes <= maxSize copies of non-atlased tiling LOD textures below 'out' (tilingLodTexturePath)
// using zero-reencode mip slicing whenever the source DDS carries mipmaps. Incremental via
// <out>\lodlite\tiling.manifest; returns ready source paths in stats.ready.
TilingLodTextureStats writeTilingLodTextures(const std::set<std::string>& sources, const vfs::AssetSource& assets, const std::filesystem::path& out,
	render::Gpu* gpu, unsigned threads, uint32_t maxSize = kMaxTilingLodTextureSize);
bool tilingLodTexturesPresent(const std::filesystem::path& out, uint32_t maxSize = kMaxTilingLodTextureSize);
size_t removeUnusedTilingLodTextures(const std::filesystem::path& out, const std::set<std::string>& inUse);

// Writes <= maxSize BC7 opaque (alpha = 255) copies of non-atlased opaque LOD diffuse textures
// whose source has low/zero alpha below 'out' (opaqueTilingLodTexturePath). PBR albedo sources
// (textures\pbr\...) also get the active CS tone LUT so brightness matches writePbrLodTextures.
// Incremental via <out>\lodlite\opaque.manifest; returns ready source paths in stats.ready.
TilingLodTextureStats writeOpaqueTilingLodTextures(const std::set<std::string>& sources, const vfs::AssetSource& assets, const std::filesystem::path& out,
	render::Gpu* gpu, unsigned threads, const PbrLodTone& tone = {}, uint32_t maxSize = kMaxTilingLodTextureSize);
bool opaqueTilingLodTexturesPresent(const std::filesystem::path& out, const PbrLodTone& tone = {}, uint32_t maxSize = kMaxTilingLodTextureSize);
size_t removeUnusedOpaqueTilingLodTextures(const std::filesystem::path& out, const std::set<std::string>& inUse);

}
