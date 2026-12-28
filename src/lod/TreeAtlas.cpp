#include "TreeAtlas.h"
#include "ImageIo.h"
#include "util/Files.h"
#include "util/Text.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <format>
#include <stdexcept>

namespace lodlite::lod {

namespace {
	// Cards sit on this grid, so down to the mip where it is one pixel no pixel holds two cards.
	constexpr uint32_t kCell = 16;
	uint32_t cell(uint32_t v) { return (v + kCell - 1) & ~(kCell - 1); }

	// Box-downscale an RGBA image (only used if a single view exceeds pageWidth or pageMaxHeight).
	render::Image resizeView(const render::Image& src, uint32_t nw, uint32_t nh, bool isNormal)
	{
		render::Image dst(nw, nh);
		const float sx = static_cast<float>(src.width) / nw;
		const float sy = static_cast<float>(src.height) / nh;
		for (uint32_t y = 0; y < nh; ++y) {
			const uint32_t y0 = std::min(src.height - 1, static_cast<uint32_t>(std::floor(y * sy)));
			const uint32_t y1 = std::min(src.height, std::max(y0 + 1, static_cast<uint32_t>(std::ceil((y + 1) * sy))));
			for (uint32_t x = 0; x < nw; ++x) {
				const uint32_t x0 = std::min(src.width - 1, static_cast<uint32_t>(std::floor(x * sx)));
				const uint32_t x1 = std::min(src.width, std::max(x0 + 1, static_cast<uint32_t>(std::ceil((x + 1) * sx))));
				uint8_t* d = dst.at(x, y);
				if (isNormal) {
					float nx = 0, ny = 0, nz = 0;
					uint32_t count = 0;
					for (uint32_t py = y0; py < y1; ++py)
						for (uint32_t px = x0; px < x1; ++px) {
							const uint8_t* s = src.at(px, py);
							nx += s[0] / 127.5f - 1.0f;
							ny += (255 - s[1]) / 127.5f - 1.0f;  // baked: y up; LOD normal maps: green down
							nz += s[2] / 127.5f - 1.0f;
							++count;
						}
					const float len = std::max(std::sqrt(nx * nx + ny * ny + nz * nz), 1e-6f);
					d[0] = static_cast<uint8_t>(std::clamp((nx / len) * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
					d[1] = static_cast<uint8_t>(std::clamp((ny / len) * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
					d[2] = static_cast<uint8_t>(std::clamp((nz / len) * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
					d[3] = 255;
				} else {
					float r = 0, g = 0, b = 0, a = 0;
					float rCov = 0, gCov = 0, bCov = 0;
					uint32_t count = 0, cov = 0;
					for (uint32_t py = y0; py < y1; ++py)
						for (uint32_t px = x0; px < x1; ++px) {
							const uint8_t* s = src.at(px, py);
							r += s[0], g += s[1], b += s[2], a += s[3];
							++count;
							if (s[3] >= 128) {
								rCov += s[0], gCov += s[1], bCov += s[2];
								++cov;
							}
						}
					const float denom = cov > 0 ? static_cast<float>(cov) : static_cast<float>(std::max(count, 1u));
					d[0] = static_cast<uint8_t>(std::clamp((cov > 0 ? rCov : r) / denom + 0.5f, 0.0f, 255.0f));
					d[1] = static_cast<uint8_t>(std::clamp((cov > 0 ? gCov : g) / denom + 0.5f, 0.0f, 255.0f));
					d[2] = static_cast<uint8_t>(std::clamp((cov > 0 ? bCov : b) / denom + 0.5f, 0.0f, 255.0f));
					d[3] = static_cast<uint8_t>(std::clamp(a / std::max(count, 1u) + 0.5f, 0.0f, 255.0f));
				}
			}
		}
		return dst;
	}

	// True when filename is "<stemLower>.<digits>.dds" or "<stemLower>.<digits>_n.dds"; sets pageIndex.
	bool parsePagedTreeFile(std::string_view fileNameLower, std::string_view stemLower, uint32_t& pageIndex)
	{
		if (fileNameLower.size() <= stemLower.size() + 5)
			return false;
		if (!fileNameLower.starts_with(stemLower) || fileNameLower[stemLower.size()] != '.')
			return false;
		std::string_view rest = fileNameLower.substr(stemLower.size() + 1);
		if (rest.ends_with("_n.dds"))
			rest.remove_suffix(6);
		else if (rest.ends_with(".dds"))
			rest.remove_suffix(4);
		else
			return false;
		if (rest.empty())
			return false;
		uint32_t n = 0;
		const auto [ptr, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), n);
		if (ec != std::errc{} || ptr != rest.data() + rest.size())
			return false;
		pageIndex = n;
		return true;
	}
}

std::string treeAtlasPagePath(std::string_view baseDdsPath, uint32_t page, bool normal)
{
	std::string_view stem = baseDdsPath;
	if (stem.size() >= 4 && iequals(stem.substr(stem.size() - 4), ".dds"))
		stem.remove_suffix(4);
	if (page == 0)
		return std::format("{}{}.dds", stem, normal ? "_n" : "");
	return std::format("{}.{}{}.dds", stem, page, normal ? "_n" : "");
}

TreeAtlas TreeAtlas::pack(const std::vector<const TreeImpostor*>& trees, uint32_t pageWidth, uint32_t pageMaxHeight)
{
	TreeAtlas atlas;
	if (trees.empty())
		return atlas;

	struct ViewItem {
		size_t view = 0;
		uint32_t w = 0, h = 0;
	};
	struct TreeGroup {
		const TreeImpostor* tree = nullptr;
		uint32_t maxH = 0;
		std::vector<ViewItem> views;
	};
	std::vector<TreeGroup> groups;
	groups.reserve(trees.size());
	for (const TreeImpostor* t : trees) {
		if (!t || t->cards.empty())
			continue;
		TreeGroup g{t, 0, {}};
		g.views.reserve(t->cards.size());
		for (size_t vi = 0; vi < t->cards.size(); ++vi) {
			uint32_t w = std::max(4u, t->cards[vi].image.color.width);
			uint32_t h = std::max(4u, t->cards[vi].image.color.height);
			if (w > pageWidth || h > pageMaxHeight) {
				const float s = std::min(static_cast<float>(pageWidth) / w, static_cast<float>(pageMaxHeight) / h);
				w = std::clamp((static_cast<uint32_t>(std::floor(w * s)) & ~3u), 4u, pageWidth);
				h = std::clamp((static_cast<uint32_t>(std::floor(h * s)) & ~3u), 4u, pageMaxHeight);
			}
			g.maxH = std::max(g.maxH, h);
			g.views.push_back({vi, w, h});
		}
		// Tallest cards first within each tree, so they share shelves of their height.
		std::ranges::stable_sort(g.views, [](const ViewItem& a, const ViewItem& b) { return a.h > b.h; });
		groups.push_back(std::move(g));
	}
	if (groups.empty())
		return atlas;
	std::ranges::stable_sort(groups, [](const TreeGroup& a, const TreeGroup& b) { return a.maxH > b.maxH; });

	struct Shelf {
		uint32_t y = 0, h = 0, x = 0;
	};
	struct PagePlan {
		uint32_t usedY = 0;
		std::vector<Shelf> shelves;
		std::vector<Placed> items;
	};
	std::vector<PagePlan> plans;

	auto tryPlaceGroup = [&](PagePlan& plan, const TreeGroup& g) -> bool {
		std::vector<Shelf> shelves = plan.shelves;
		uint32_t usedY = plan.usedY;
		std::vector<Placed> placed;
		placed.reserve(g.views.size());
		for (const auto& v : g.views) {
			// Best-fit existing shelf whose height matches closely (a small card must not
			// waste half the height of a tall shelf).
			size_t bestShelf = SIZE_MAX;
			uint32_t bestWaste = UINT32_MAX;
			for (size_t si = 0; si < shelves.size(); ++si) {
				const auto& sh = shelves[si];
				if (sh.h >= cell(v.h) && sh.x + cell(v.w) <= pageWidth) {
					const uint32_t waste = sh.h - cell(v.h);
					if (waste <= v.h / 2 && waste < bestWaste) {
						bestWaste = waste;
						bestShelf = si;
					}
				}
			}
			if (bestShelf != SIZE_MAX) {
				auto& sh = shelves[bestShelf];
				placed.push_back({g.tree, v.view, v.w, v.h, sh.x, sh.y});
				sh.x += cell(v.w);
			} else if (usedY + cell(v.h) <= pageMaxHeight) {
				shelves.push_back({usedY, cell(v.h), cell(v.w)});
				placed.push_back({g.tree, v.view, v.w, v.h, 0, usedY});
				usedY += cell(v.h);
			} else {
				// Last-resort: accept any existing shelf with enough room regardless of height waste.
				for (size_t si = 0; si < shelves.size(); ++si) {
					const auto& sh = shelves[si];
					if (sh.h >= cell(v.h) && sh.x + cell(v.w) <= pageWidth) {
						const uint32_t waste = sh.h - cell(v.h);
						if (waste < bestWaste) {
							bestWaste = waste;
							bestShelf = si;
						}
					}
				}
				if (bestShelf == SIZE_MAX)
					return false;
				auto& sh = shelves[bestShelf];
				placed.push_back({g.tree, v.view, v.w, v.h, sh.x, sh.y});
				sh.x += cell(v.w);
			}
		}
		plan.shelves = std::move(shelves);
		plan.usedY = usedY;
		plan.items.insert(plan.items.end(), placed.begin(), placed.end());
		return true;
	};

	for (const auto& g : groups) {
		bool placed = false;
		for (auto& plan : plans) {
			if (tryPlaceGroup(plan, g)) {
				placed = true;
				break;
			}
		}
		if (!placed) {
			plans.emplace_back();
			if (!tryPlaceGroup(plans.back(), g))
				throw std::runtime_error(std::format("tree atlas: model '{}' does not fit in a {}x{} page", g.tree->model, pageWidth, pageMaxHeight));
		}
	}

	atlas.pages_.resize(plans.size());
	for (uint32_t pi = 0; pi < static_cast<uint32_t>(plans.size()); ++pi) {
		auto& plan = plans[pi];
		const uint32_t height = std::max(4u, std::bit_ceil(plan.usedY));
		auto& page = atlas.pages_[pi];
		page.width = pageWidth;
		page.height = height;
		page.items = std::move(plan.items);
		for (const auto& it : page.items) {
			auto& entry = atlas.entries_[it.tree];
			entry.page = pi;
			entry.rects.resize(it.tree->cards.size());
			entry.rects[it.view] = {float(it.x) / pageWidth, float(it.y) / height, float(it.x + it.w) / pageWidth, float(it.y + it.h) / height};
		}
	}
	return atlas;
}

std::optional<uint32_t> TreeAtlas::page(const TreeImpostor& tree) const
{
	auto it = entries_.find(&tree);
	return it == entries_.end() ? std::nullopt : std::optional<uint32_t>(it->second.page);
}

const AtlasRect* TreeAtlas::rect(const TreeImpostor& tree, size_t view) const
{
	auto it = entries_.find(&tree);
	return it == entries_.end() || view >= it->second.rects.size() ? nullptr : &it->second.rects[view];
}

void TreeAtlas::write(const std::filesystem::path& ddsFile, render::Gpu* gpu) const
{
	const std::string base = pathU8(ddsFile);
	for (uint32_t pi = 0; pi < static_cast<uint32_t>(pages_.size()); ++pi) {
		const auto& page = pages_[pi];
		render::Image color(page.width, page.height);
		render::Image normal(page.width, page.height);
		// Fill unused atlas texels with flat tangent normal (0, 0, 1) so mipmaps never bleed black across tile seams.
		for (size_t i = 0; i < normal.rgba.size(); i += 4) {
			normal.rgba[i + 0] = 128;
			normal.rgba[i + 1] = 128;
			normal.rgba[i + 2] = 255;
			normal.rgba[i + 3] = 255;
		}
		std::vector<render::CoverageRegion> cards;
		cards.reserve(page.items.size());
		for (const auto& it : page.items) {
			const auto& v = it.tree->cards[it.view].image;
			if (v.color.rgba.empty() || v.normal.rgba.empty())
				throw std::logic_error(std::format("tree atlas: card image for '{}' was released before write()", it.tree->model));
			const bool resized = it.w != v.color.width || it.h != v.color.height;
			if (!resized) {
				for (uint32_t row = 0; row < it.h; ++row) {
					std::copy_n(v.color.at(0, row), size_t(it.w) * 4, color.at(it.x, it.y + row));
					const uint8_t* s = v.normal.at(0, row);
					uint8_t* d = normal.at(it.x, it.y + row);
					for (uint32_t px = 0; px < it.w; ++px, s += 4, d += 4) {
						d[0] = s[0];
						d[1] = static_cast<uint8_t>(255 - s[1]);  // baked: y up; LOD normal maps: green down
						d[2] = s[2];
						d[3] = 255;
					}
				}
			} else {
				const auto rc = resizeView(v.color, it.w, it.h, false);
				const auto rn = resizeView(v.normal, it.w, it.h, true);
				for (uint32_t row = 0; row < it.h; ++row) {
					std::copy_n(rc.at(0, row), size_t(it.w) * 4, color.at(it.x, it.y + row));
					std::copy_n(rn.at(0, row), size_t(it.w) * 4, normal.at(it.x, it.y + row));
				}
			}
			cards.push_back({it.x, it.y, cell(it.w), cell(it.h)});
		}
		render::saveDds(color, u8path(treeAtlasPagePath(base, pi, false)), {render::DdsFormat::BC7, 0.5f, true, cards}, gpu);
		render::saveDds(normal, u8path(treeAtlasPagePath(base, pi, true)), {render::DdsFormat::BC7}, gpu);
	}
	// Remove stale higher-numbered page files left over when a modlist shrinks to fewer pages.
	std::error_code ec;
	const std::string stemLower = lower(pathU8(ddsFile.stem()));
	if (pages_.empty()) {
		std::filesystem::remove(u8path(treeAtlasPagePath(base, 0, false)), ec);
		std::filesystem::remove(u8path(treeAtlasPagePath(base, 0, true)), ec);
	}
	for (const auto& e : std::filesystem::directory_iterator(ddsFile.parent_path(), ec)) {
		uint32_t pageIdx = 0;
		if (parsePagedTreeFile(lower(pathU8(e.path().filename())), stemLower, pageIdx) && pageIdx >= pages_.size())
			std::filesystem::remove(e.path(), ec);
	}
}

}
