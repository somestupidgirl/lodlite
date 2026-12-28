#pragma once
// One or more 4096x<=4096 texture pairs holding every card of a set of trees, for billboards
// in object LOD. All cards of a given tree live on the same page so each tree draws in one
// treepassthru shape, without ever exceeding 4096px or downscaling cards.
#include "ImageIo.h"
#include "TreeImpostors.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lodlite::render {
class Gpu;
}

namespace lodlite::lod {

struct AtlasRect {
	float u0, v0, u1, v1;  // v0 = top
};

// Page path derived from page 0's path (<dir>\<world>.dds):
//   page 0 -> <dir>\<world>.dds / <dir>\<world>_n.dds
//   page N -> <dir>\<world>.<N>.dds / <dir>\<world>.<N>_n.dds
std::string treeAtlasPagePath(std::string_view baseDdsPath, uint32_t page, bool normal = false);

class TreeAtlas {
public:
	static constexpr uint32_t kDefaultPageSize = 4096;

	// Shelf-packs every card of 'trees' into one or more pages up to pageWidth x pageMaxHeight,
	// keeping all cards of each tree on the same page and rounding each page's height up to a
	// power of two. Never forces an 8K single texture or downscales trees just to fit one page.
	static TreeAtlas pack(const std::vector<const TreeImpostor*>& trees, uint32_t pageWidth = kDefaultPageSize, uint32_t pageMaxHeight = kDefaultPageSize);

	// Page index holding 'tree' (all of its cards share this page); nullopt if not packed.
	std::optional<uint32_t> page(const TreeImpostor& tree) const;

	// UV rectangle of one card on its page; nullptr when the tree is not in the atlas.
	const AtlasRect* rect(const TreeImpostor& tree, size_t card) const;

	uint32_t pageCount() const { return static_cast<uint32_t>(pages_.size()); }
	uint32_t width(uint32_t page = 0) const { return page < pages_.size() ? pages_[page].width : 0; }
	uint32_t height(uint32_t page = 0) const { return page < pages_.size() ? pages_[page].height : 0; }

	// Paints and writes every page one at a time (<file>.dds + <file>_n.dds for page 0,
	// <stem>.<p>.dds + <stem>.<p>_n.dds for p >= 1) and removes any stale higher-numbered page
	// files left by an earlier build. Must be called before TreeImpostorCache::releaseImages().
	void write(const std::filesystem::path& ddsFile, render::Gpu* gpu) const;

private:
	struct Placed {
		const TreeImpostor* tree = nullptr;
		size_t view = 0;
		uint32_t w = 0, h = 0, x = 0, y = 0;
	};
	struct Page {
		uint32_t width = 0, height = 0;
		std::vector<Placed> items;
	};
	struct Entry {
		uint32_t page = 0;
		std::vector<AtlasRect> rects;
	};
	std::vector<Page> pages_;
	std::unordered_map<const TreeImpostor*, Entry> entries_;
};

}
