#pragma once
// Cards of full tree models (TreeCloud: albedo and normals per card), baked on the GPU and
// cached on disk by content: a tree is redrawn only when its mesh, its textures or the
// bake settings change. TreeBillboards places them in the chunks.
#include "LodMaterials.h"
#include "TreeCloud.h"
#include "ViewBaker.h"
#include "vfs/AssetSource.h"

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lodlite::lod {

// Near: LOD4 and stand-ins. Far: LOD8 and up, fewer cards at a lower resolution.
enum class TreeDetail { Near, Far };

struct TreeBakeConfig {
	TreeCloudSettings nearCards{16, 2}, farCards{8, 2};
	float pbrVertexOcclusion = 1;  // ShadeSettings::pbrVertexOcclusion, as the user's game has it
	float farResolution = 0.5f;  // of image.maxSize, which is the near pixels along the tree's largest side
	// Unlit albedo + gentle linear-space crown self-AO: the sun and sky come from the game's shader
	// through the baked normals. Both are then fitted to how the game lights the full tree
	// (TreeLight): the crown normal is shaped per tree, and the colours are scaled.
	render::BakeSettings image = [] {
		render::BakeSettings s;
		s.maxSize = 384;
		// Convert linear PBR tree albedos with gamma 1.85 so they match full 3D PBR trees
		// under both CS default (PBRLightingScale = 0.65 with LinearLighting off) and CS
		// LinearLighting on (colorGamma ~1.8); non-PBR trees are unaffected.
		s.pbrAlbedoGamma = 1.85f;
		s.crownOcclusion = 0.20f;
		s.crownNormalBlend = 0.75f;
		s.lightAmbient = 1.0f;
		s.lightDirect = 0.0f;
		return s;
	}();
};

// Changes when the same tree would bake to other images (bake version, cards, image settings):
// part of every impostor key, and of the world build's inputs key.
uint64_t treeBakeKey(const TreeBakeConfig& cfg);

struct TreeCard {
	render::BakedView image;  // depth left empty
	float offset = 0;         // the card's plane: distance from the model origin along image.view.dir
	bool wood = false;        // trunk and branches, else leaves
	float lean = 0;           // leaf cards: how far (radians) normals tip toward the viewer (TreeLight)

	// Vertex normal of the quad seen from the front (looking along image.view.dir) or from behind,
	// which decides what the baked normals mean there. Wood is mirrored: it faces the viewer from
	// either side. Leaves are lit by where they are in the crown, the same on both sides and on
	// cards that cross, but for the lean: an upright normal tips toward whoever looks.
	render::Vec3 vertexNormal(bool behind) const;
};

struct TreeImpostor {
	std::string model;  // meshes\\...
	uint64_t key = 0;   // content key (mesh, textures, settings)
	std::vector<TreeCard> cards;  // near ones first
	uint32_t nearCount = 0;
	float bottom = 0, top = 0;  // model-space Z of the whole tree
	std::vector<std::string> deps;  // normalized mesh + diffuse/normal texture paths for dependency tracking

	// Range [first, last) in 'cards'.
	std::pair<size_t, size_t> range(TreeDetail d) const
	{
		return d == TreeDetail::Near ? std::pair<size_t, size_t>{0, nearCount} : std::pair<size_t, size_t>{nearCount, cards.size()};
	}
	// False after TreeImpostorCache::releaseImages() drops card pixel buffers (geometry/metadata remain valid).
	bool imagesLoaded() const
	{
		return cards.empty() || (!cards.front().image.color.rgba.empty() && !cards.front().image.normal.rgba.empty());
	}
};

// Fills cards, nearCount, bottom and top. No cards when the model draws nothing.
void bakeTreeCards(TreeImpostor& tree, render::ViewBaker& baker, const std::vector<nif::Mesh>& meshes, const TreeBakeConfig& cfg);

class TreeImpostorCache {
public:
	// pbr: PGLite's TruePBR rules, applied to each tree model as the game loads it (null: the file as it is).
	TreeImpostorCache(const vfs::AssetSource& assets, render::Gpu& gpu, std::filesystem::path dir, TreeBakeConfig cfg, const PbrPatcher* pbr = nullptr);
	~TreeImpostorCache();

	// Model path with or without "meshes\\". nullptr when it cannot be read or draws nothing.
	// Bakes (GPU) or loads on first use: call from one thread.
	const TreeImpostor* get(const std::string& model);
	// Lookup only, for impostors get() already produced; safe from several threads while no
	// get() runs.
	const TreeImpostor* find(const std::string& model) const;
	// Drops card RGBA buffers (for entries backed by the on-disk .bin cache) and clears the
	// ViewBaker GPU texture cache. Metadata/geometry remain valid for find() and TreeBillboards;
	// a later get() for another world reloads card pixels from disk on demand. Call from one thread.
	void releaseImages();

	struct Stats {
		size_t baked = 0, loaded = 0, failed = 0;
		double bakeSeconds = 0;
		std::vector<std::string> failedModels;  // missing, unreadable, or the bake drew nothing
		std::vector<std::string> emptyModels;   // read fine but no shapes: removed by a mod (no LOD is right)
	};
	const Stats& stats() const { return stats_; }
	const std::vector<std::string>& missingTextures() const;

private:
	uint64_t textureHash(const std::string& path);

	const vfs::AssetSource& assets_;
	const PbrPatcher* pbr_;
	std::filesystem::path dir_;
	TreeBakeConfig cfg_;
	std::unique_ptr<render::ViewBaker> baker_;
	std::unordered_map<std::string, std::unique_ptr<TreeImpostor>> trees_;  // null entry = failed
	std::unordered_map<std::string, uint64_t> textureHashes_;  // this run, by path
	// Texture content hashes by stamp, kept in <dir>\textures.memo: reading every tree texture
	// again took seconds on each start.
	std::unordered_map<uint64_t, uint64_t> memo_;
	bool memoChanged_ = false;
	Stats stats_;
};

}
