#include "world/TerrainLayers.h"

#include "util/Parallel.h"
#include "world/Builder.h"
#include "world/LandWalk.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace lodlite::world {

using namespace esp;

namespace {
	// BTXT / ATXT: LTEX, quadrant, unused byte, layer number (ATXT; BTXT has none).
	struct LayerHeader {
		uint32_t texture;
		uint8_t quadrant;
		uint16_t order;
	};
	std::optional<LayerHeader> readHeader(std::span<const uint8_t> f, const LoadOrder& lo, size_t idx)
	{
		if (f.size() < 8 || f[4] > 3)
			return std::nullopt;
		const uint32_t local = rd<uint32_t>(f, 0);
		return LayerHeader{local ? lo.globalize(idx, local) : 0, f[4], rd<uint16_t>(f, 6)};
	}

	// The layers of one LAND; nullopt when it has no readable heights (Terrain skips it too).
	std::optional<LandCellLayers> readLayers(const RecordView& r, const LoadOrder& lo, size_t idx)
	{
		LandCellLayers c;
		bool heights = false;
		LandAlphaLayer* last = nullptr;  // the ATXT a VTXT belongs to
		forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
			if (t == sig("VHGT"))
				heights = f.size() >= kHeightsFieldSize;
			else if (t == sig("BTXT")) {
				if (const auto h = readHeader(f, lo, idx))
					c.quadrants[h->quadrant].base = h->texture;
				last = nullptr;
			} else if (t == sig("ATXT")) {
				last = nullptr;
				if (const auto h = readHeader(f, lo, idx))
					last = &c.quadrants[h->quadrant].alpha.emplace_back(LandAlphaLayer{h->texture, h->order, {}});
			} else if (t == sig("VTXT") && last) {  // {uint16 position, 2 unused, float opacity}
				for (size_t o = 0; o + 8 <= f.size(); o += 8) {
					const uint16_t pos = rd<uint16_t>(f, o);
					const float a = rd<float>(f, o + 4);
					if (pos < last->opacity.size() && std::isfinite(a))
						last->opacity[pos] = uint8_t(std::lround(std::clamp(a, 0.0f, 1.0f) * 255.0f));
				}
			} else if (t == sig("VCLR") && f.size() >= 33 * 33 * 3)
				c.colors.assign(f.begin(), f.begin() + 33 * 33 * 3);
		});
		if (!heights)
			return std::nullopt;
		for (auto& q : c.quadrants)
			std::ranges::stable_sort(q.alpha, {}, &LandAlphaLayer::order);
		return c;
	}
}

TerrainLayers TerrainLayers::build(const LoadOrder& lo, uint32_t worldId)
{
	const auto order = lo.landOrder();  // with terrain-only plugins (LoadOrder::addTerrainOnly)
	std::vector<std::vector<std::pair<uint64_t, LandCellLayers>>> data(order.size());  // per plugin, file order
	parallelFor(order.size(), 0, [&](size_t k) {
		const size_t i = order[k];
		if (isGeneratedLodPlugin(lo.entry(i).plugin.name()))
			return;
		walkWorldLand(lo, i, worldId, {.land = [&](const RecordView& r, std::array<int, 2> grid) {
			if (auto c = readLayers(r, lo, i))
				data[k].emplace_back(cellKey(grid[0], grid[1]), std::move(*c));
		}});
	});
	TerrainLayers t;
	for (auto& d : data)  // load order: later plugins win
		for (auto& [k, c] : d)
			t.cells_[k] = std::move(c);
	return t;
}

const LandCellLayers* TerrainLayers::cell(int x, int y) const
{
	const auto it = cells_.find(cellKey(x, y));
	return it == cells_.end() ? nullptr : &it->second;
}

TerrainLayers TerrainLayers::withTextureSwaps(const std::unordered_map<uint32_t, uint32_t>& swaps, size_t* swappedCells) const
{
	TerrainLayers r = *this;
	size_t changed = 0;
	auto swap = [&](uint32_t& t) {
		if (const auto it = swaps.find(t); it != swaps.end() && it->second != t) {
			t = it->second;
			return true;
		}
		return false;
	};
	if (!swaps.empty())
		for (auto& [k, c] : r.cells_) {
			bool any = false;
			for (auto& q : c.quadrants) {
				any |= swap(q.base);
				for (auto& a : q.alpha)
					any |= swap(a.texture);
			}
			changed += any;
		}
	if (swappedCells)
		*swappedCells = changed;
	return r;
}

}
