#pragma once
// Trees in object LOD: the cards of each tree's cloud (TreeCloud, baked by TreeImpostors), placed at
// its references. A card is one quad drawn from both sides, as two back-to-back single-sided ones;
// all of them share the treepassthru shapes of their atlas page.
#include "ObjectChunk.h"
#include "TreeAtlas.h"
#include "TreeLight.h"

namespace lodlite::lod {

// Bump when billboard mesh geometry changes independently of atlas textures (invalidates tree chunks).
inline constexpr uint32_t kTreeBillboardVersion = 5;  // 5: leaf cards lit alike from both sides; 4: brighter vertex colours, no soft light flag; 3: billboard cloud

struct BillboardStyle {
	std::string diffuse, normal;      // atlas paths as the game loads them (textures\\...)
	uint32_t flags1 = 0x80000000;     // ZBuffer_Test
	// Single-sided back-to-back meshes (no Double_Sided: Skyrim's LOD shader never flips TBN on
	// backfaces). No Soft_, Rim_ or Back_Lighting: the game has no object LOD shader with them, so
	// they did nothing; the light a crown lets through is in the baked normals (TreeLight).
	uint32_t flags2 = 0x00000021;     // ZBuffer_Write | Vertex_Colors
	// Vertex colour (grey) per tree: brightness +- variance, hashed from the tree's position, times
	// cardShade. The cards' colours are fitted for the mean of it.
	float brightness = kCardBrightness, brightnessVariance = 0.07f;
};

// Which tree references get LOD at all.
struct TreeLodRules {
	float minHeight = 300;  // model height above its origin x ref scale, in units; ferns, grass and shrubs stay out
};

bool wantsBillboard(const TreeImpostor& tree, float scale, const TreeLodRules& rules);

// Impostors the given trees need in the atlas (each once, in first-use order).
std::vector<const TreeImpostor*> billboardSet(const std::vector<TreeInstance>& trees, TreeImpostorCache& cache, const TreeLodRules& rules);

struct BillboardStats {
	size_t trees = 0, quads = 0, triangles = 0;
	size_t small = 0;    // below TreeLodRules::minHeight
	size_t skipped = 0;  // no impostor (model unreadable) or not in the atlas
};

// Appends billboards for 'trees' to 'shapes' (one shape per large-ref state, split at the
// 16-bit vertex limit).
// Uses impostors already in the cache (billboardSet put them there); thread-safe.
BillboardStats appendBillboards(std::vector<nif::LodShape>& shapes, const std::vector<TreeInstance>& trees, const TreeImpostorCache& cache,
	const TreeAtlas& atlas, const BillboardStyle& style, const TreeLodRules& rules, TreeDetail detail);

}
