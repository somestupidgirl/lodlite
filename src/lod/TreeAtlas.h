#pragma once
// One texture pair holding every view of a set of trees, for billboards in object LOD.
#include "TreeImpostors.h"

#include <filesystem>
#include <unordered_map>

namespace lodlite::render {
class Gpu;
}

namespace lodlite::lod {

struct AtlasRect {
	float u0, v0, u1, v1;  // v0 = top
};

class TreeAtlas {
public:
	// Shelf-packs every view of 'trees' into an atlas 'width' wide; the height is rounded up
	// to a power of two. When allowDownscale is false, throws if taller than maxHeight; when
	// true, uniformly scales views down just enough to fit within width x maxHeight.
	static TreeAtlas pack(const std::vector<const TreeImpostor*>& trees, uint32_t width = 4096, uint32_t maxHeight = 8192, bool allowDownscale = false);

	// UV rectangle of one view; nullptr when the tree is not in the atlas.
	const AtlasRect* rect(const TreeImpostor& tree, size_t view) const;

	uint32_t width() const { return color_.width; }
	uint32_t height() const { return color_.height; }

	// <file>.dds (albedo, A = coverage, mip alpha kept for alpha testing) and <file>_n.dds
	// (tangent-space normals as the LOD shader reads them: R right, G down, B out).
	void write(const std::filesystem::path& ddsFile, render::Gpu* gpu) const;

private:
	std::unordered_map<const TreeImpostor*, std::vector<AtlasRect>> rects_;
	render::Image color_, normal_;
};

}
