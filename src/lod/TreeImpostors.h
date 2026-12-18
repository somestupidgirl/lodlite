#pragma once
// Rendered views of full tree models (albedo, normals, depth), baked on the GPU and
// cached on disk by content: a tree is redrawn only when its mesh, its textures or the
// bake settings change. Billboards use them now; impostors can use the same data.
#include "LodMaterials.h"
#include "ViewBaker.h"
#include "vfs/AssetSource.h"

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace lodlite::lod {

// 'sides' vertical planes through the trunk, spread over 180 degrees (each plane is seen
// from both faces), plus an optional horizontal plane seen from above. Default: front + side,
// the two crossed cards of TexGen / DynDOLOD. 4 sides + top (before bake version 5) showed the
// union of four silhouettes plus a flat disc ("too fluffy") at 2.5x the triangles.
struct TreeViewSet {
	int sides = 2;
	bool top = false;
};

// Side views first (camera looking along +Y turned by k*180/sides degrees), then top.
std::vector<render::View> treeViews(const TreeViewSet& set);

struct TreeBakeConfig {
	TreeViewSet views;
	// PBR albedo as LOD shows it: billboards sit in object LOD next to the converted textures.
	render::BakeSettings image = [] {
		render::BakeSettings s;
		s.pbrAlbedoGamma = kPbrLodGamma;
		s.coverageThreshold = 0.5f;  // TexGen: MSAA, then alpha cut at 128
		// The light below gives the crown its shape; CrownShade on top of it darkened narrow
		// crown tops (pine: mean 34 vs TexGen's 48; without: 47.4, contrast 17.2 vs 15.7).
		s.crownOcclusion = 0.0f;
		s.lightAmbient = 0.6f;  // TexGen / PenguLOD billboard light
		s.lightDirect = 1.35f;
		return s;
	}();
};

// Changes when the same tree would bake to other images (bake version, views, image settings):
// part of every impostor key, and of the world build's inputs key.
uint64_t treeBakeKey(const TreeBakeConfig& cfg);

struct TreeImpostor {
	std::string model;  // meshes\\...
	uint64_t key = 0;   // content key (mesh, textures, settings)
	TreeViewSet set;
	std::vector<render::BakedView> views;  // treeViews(set) order
	float topHeight = 0;  // model-space Z for the horizontal plane (median depth seen from above)
};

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
	// Drops the impostors held in memory (a few MB each: colour, normal and depth per view), keeping
	// each one's key, so a later get() reloads it from its cache file without reading the model
	// again. Call between world builds: a run of every world and season otherwise held every
	// tree it met (about 8 GB). Pointers from get() and find() are invalid after it.
	void release();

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
	std::unordered_map<std::string, uint64_t> releasedKeys_;  // by path: impostors release() dropped
	std::unordered_map<std::string, uint64_t> textureHashes_;  // this run, by path
	// Texture content hashes by stamp, kept in <dir>\textures.memo: reading every tree texture
	// again took seconds on each start.
	std::unordered_map<uint64_t, uint64_t> memo_;
	bool memoChanged_ = false;
	Stats stats_;
};

}
