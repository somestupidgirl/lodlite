#include "TreeAtlas.h"
#include "ImageIo.h"
#include "util/Files.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <stdexcept>

namespace lodlite::lod {

namespace {
	// Box-downscale an RGBA image (color with alpha, or tangent-space normal with green-flip).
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
}

TreeAtlas TreeAtlas::pack(const std::vector<const TreeImpostor*>& trees, uint32_t width, uint32_t maxHeight, bool allowDownscale)
{
	struct Item {
		const TreeImpostor* tree;
		size_t view;
		uint32_t srcW, srcH;
		uint32_t w = 0, h = 0, x = 0, y = 0;
	};
	std::vector<Item> items;
	for (auto* t : trees)
		for (size_t v = 0; v < t->views.size(); ++v)
			items.push_back({t, v, t->views[v].color.width, t->views[v].color.height});

	auto layout = [&](float scale) -> uint32_t {
		for (auto& it : items) {
			if (scale >= 0.999f) {
				it.w = it.srcW;
				it.h = it.srcH;
			} else {
				// Round to multiples of 4 for BC7 block alignment.
				it.w = std::max(4u, (static_cast<uint32_t>(std::lround(it.srcW * scale)) + 2u) & ~3u);
				it.h = std::max(4u, (static_cast<uint32_t>(std::lround(it.srcH * scale)) + 2u) & ~3u);
			}
			it.w = std::min(it.w, width);
		}
		std::ranges::stable_sort(items, [](const Item& a, const Item& b) { return a.h > b.h; });
		uint32_t x = 0, y = 0, shelf = 0;
		for (auto& it : items) {
			if (it.w > width)
				return UINT32_MAX;
			if (x + it.w > width) {
				y += shelf;
				x = shelf = 0;
			}
			it.x = x, it.y = y;
			x += it.w;
			shelf = std::max(shelf, it.h);
		}
		return y + shelf;
	};

	float scale = 1.0f;
	uint32_t used = layout(scale);
	if (used > maxHeight) {
		if (!allowDownscale)
			throw std::runtime_error(std::format("tree atlas: {} trees need {}x{} pixels, more than {}", trees.size(), width, used, maxHeight));
		while (used > maxHeight && scale > 0.20f) {
			scale *= std::min(0.92f, std::sqrt(static_cast<float>(maxHeight) / static_cast<float>(used)) * 0.97f);
			used = layout(scale);
		}
		if (used > maxHeight)
			throw std::runtime_error(std::format("tree atlas: {} trees do not fit in {}x{} even scaled down", trees.size(), width, maxHeight));
	}
	const uint32_t height = std::max(4u, std::bit_ceil(used));

	TreeAtlas a;
	a.color_ = render::Image(width, height);
	a.normal_ = render::Image(width, height);
	// Fill unused atlas texels with flat tangent normal (0, 0, 1) so mipmaps never bleed black across tile seams.
	for (size_t i = 0; i < a.normal_.rgba.size(); i += 4) {
		a.normal_.rgba[i + 0] = 128;
		a.normal_.rgba[i + 1] = 128;
		a.normal_.rgba[i + 2] = 255;
		a.normal_.rgba[i + 3] = 255;
	}
	for (auto& it : items) {
		const auto& v = it.tree->views[it.view];
		const bool resized = it.w != v.color.width || it.h != v.color.height;
		if (!resized) {
			for (uint32_t row = 0; row < it.h; ++row) {
				std::copy_n(v.color.at(0, row), size_t(it.w) * 4, a.color_.at(it.x, it.y + row));
				const uint8_t* s = v.normal.at(0, row);
				uint8_t* d = a.normal_.at(it.x, it.y + row);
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
				std::copy_n(rc.at(0, row), size_t(it.w) * 4, a.color_.at(it.x, it.y + row));
				std::copy_n(rn.at(0, row), size_t(it.w) * 4, a.normal_.at(it.x, it.y + row));
			}
		}
		auto& rects = a.rects_[it.tree];
		rects.resize(it.tree->views.size());
		rects[it.view] = {float(it.x) / width, float(it.y) / height, float(it.x + it.w) / width, float(it.y + it.h) / height};
	}
	return a;
}

const AtlasRect* TreeAtlas::rect(const TreeImpostor& tree, size_t view) const
{
	auto it = rects_.find(&tree);
	return it == rects_.end() || view >= it->second.size() ? nullptr : &it->second[view];
}

void TreeAtlas::write(const std::filesystem::path& ddsFile, render::Gpu* gpu) const
{
	render::saveDds(color_, ddsFile, {render::DdsFormat::BC7, 0.5f, true}, gpu);
	auto n = ddsFile;
	n.replace_filename(u8path(pathU8(ddsFile.stem()) + "_n.dds"));
	render::saveDds(normal_, n, {render::DdsFormat::BC7}, gpu);
}

}
