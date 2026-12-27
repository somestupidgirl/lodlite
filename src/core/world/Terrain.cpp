#include "world/Terrain.h"

#include "util/Hash.h"
#include "util/IntMath.h"
#include "util/Parallel.h"
#include "world/Builder.h"
#include "world/LandWalk.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace lodlite::world {

using namespace esp;

namespace {
	struct LandCell {
		int x, y;
		std::array<float, Terrain::kGrid * Terrain::kGrid> h;
	};
	struct WaterCell {
		int x, y;
		std::optional<float> height;  // nullopt: the cell has no water
	};
	struct PluginTerrain {
		std::vector<LandCell> land;
		std::vector<WaterCell> water;
		struct Defaults {
			std::optional<float> land, water;  // WRLD DNAM
		};
		std::optional<Defaults> defaults;  // set when the plugin's WRLD record has a DNAM (else an earlier one stands)
	};

	constexpr uint8_t kCellHasWater = 0x02;  // CELL DATA flags
	// XCLW values at or above this mean "the world's default" (the engine writes FLT_MAX).
	constexpr float kWaterDefault = 1e30f;
	// XCLW 0x4F7FFFC9 (4294953216.0): the Creation Kit's "no water" height, found on cells that
	// keep the has-water flag. Read as a height it puts the surface four billion units up, and
	// the under-water clip would drop every object of the cell.
	constexpr float kWaterNone = 1e9f;

	// VHGT: float offset, then 33 x 33 signed deltas (row major). The first column accumulates
	// down the rows, each row accumulates along itself; units of 8.
	bool readHeights(std::span<const uint8_t> f, std::array<float, Terrain::kGrid * Terrain::kGrid>& h)
	{
		constexpr int n = Terrain::kGrid;
		if (f.size() < kHeightsFieldSize)
			return false;
		float rowStart = rd<float>(f, 0);
		const auto* d = reinterpret_cast<const int8_t*>(f.data() + 4);
		for (int r = 0; r < n; ++r) {
			rowStart += d[r * n];
			float v = rowStart;
			h[r * n] = v * 8.0f;
			for (int c = 1; c < n; ++c) {
				v += d[r * n + c];
				h[r * n + c] = v * 8.0f;
			}
		}
		return true;
	}

	// The LAND records and exterior CELLs one plugin has for the world, in file order.
	PluginTerrain extract(const LoadOrder& lo, size_t idx, uint32_t worldId)
	{
		PluginTerrain out;
		walkWorldLand(lo, idx, worldId, {
			.world = [&](const RecordView& r) {
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {  // DNAM: default land height, default water height
					if (t == sig("DNAM") && f.size() >= 8)
						out.defaults = PluginTerrain::Defaults{rd<float>(f, 0), rd<float>(f, 4)};
				});
			},
			.cell = [&](const RecordView& r, std::array<int, 2> grid) {
				uint8_t flags = 0;
				float water = kWaterDefault;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("DATA") && !f.empty())
						flags = f[0];
					else if (t == sig("XCLW") && f.size() >= 4)
						water = rd<float>(f, 0);
				});
				std::optional<float> h;
				if (flags & kCellHasWater)
					h = water;  // kWaterDefault until resolved against the world default
				out.water.push_back({grid[0], grid[1], h});
			},
			.land = [&](const RecordView& r, std::array<int, 2> grid) {
				LandCell lc{grid[0], grid[1], {}};
				bool ok = false;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("VHGT"))
						ok = readHeights(f, lc.h);
				});
				if (ok)
					out.land.push_back(lc);
			},
		});
		return out;
	}
}

Terrain Terrain::build(const LoadOrder& lo, uint32_t worldId)
{
	const auto order = lo.landOrder();  // with terrain-only plugins (LoadOrder::addTerrainOnly)
	std::vector<PluginTerrain> data(order.size());
	parallelFor(order.size(), 0, [&](size_t k) {
		if (!isGeneratedLodPlugin(lo.entry(order[k]).plugin.name()))
			data[k] = extract(lo, order[k], worldId);
	});
	Terrain t;
	for (auto& d : data) {  // load order: later plugins win
		if (d.defaults) {
			t.defaultLand_ = d.defaults->land;
			t.defaultWater_ = d.defaults->water;
		}
		for (auto& lc : d.land) {
			auto& c = t.cells_[cellKey(lc.x, lc.y)];
			c.h = lc.h;
			c.hash = Fnv{}.bytes(c.h.data(), sizeof c.h).h | 1;
		}
		for (auto& wc : d.water)
			t.water_[cellKey(wc.x, wc.y)] = wc.height;
	}
	auto grow = [&t, first = true](uint64_t k) mutable {
		const int x = static_cast<int32_t>(k >> 32), y = static_cast<int32_t>(k);
		auto& b = t.bounds_;
		b = first ? std::array<int, 4>{x, y, x, y} : std::array<int, 4>{std::min(b[0], x), std::min(b[1], y), std::max(b[2], x), std::max(b[3], y)};
		first = false;
	};
	for (auto& [k, c] : t.cells_)
		grow(k);
	for (auto& [k, w] : t.water_)
		grow(k);
	return t;
}

std::optional<float> Terrain::height(float x, float y) const
{
	const int cx = static_cast<int>(std::floor(x / kCellSize)), cy = static_cast<int>(std::floor(y / kCellSize));
	auto it = cells_.find(cellKey(cx, cy));
	if (it == cells_.end())
		return std::nullopt;
	const float fx = (x - cx * kCellSize) / kStep, fy = (y - cy * kCellSize) / kStep;
	const int i = std::clamp(static_cast<int>(fx), 0, kGrid - 2), j = std::clamp(static_cast<int>(fy), 0, kGrid - 2);
	const float tx = std::clamp(fx - i, 0.0f, 1.0f), ty = std::clamp(fy - j, 0.0f, 1.0f);
	const auto& h = it->second.h;
	const float a = h[j * kGrid + i], b = h[j * kGrid + i + 1], c = h[(j + 1) * kGrid + i], d = h[(j + 1) * kGrid + i + 1];
	return (a * (1 - tx) + b * tx) * (1 - ty) + (c * (1 - tx) + d * tx) * ty;
}

bool Terrain::hasLand(int x, int y, int n) const
{
	for (int cx = x; cx < x + n; ++cx)
		for (int cy = y; cy < y + n; ++cy)
			if (cells_.contains(cellKey(cx, cy)))
				return true;
	return false;
}

bool Terrain::hasCell(int x, int y, int n) const
{
	for (int cx = x; cx < x + n; ++cx)
		for (int cy = y; cy < y + n; ++cy)
			if (water_.contains(cellKey(cx, cy)))
				return true;
	return false;
}

bool Terrain::hasWater(int x, int y, int n) const
{
	const float fallback = defaultLand_.value_or(0.0f);
	for (int cx = x; cx < x + n; ++cx)
		for (int cy = y; cy < y + n; ++cy) {
			if (!water_.contains(cellKey(cx, cy)))
				continue;
			if (const auto w = cellWater(cx, cy); w && fallback < *w)
				return true;
		}
	return false;
}

std::optional<float> Terrain::vertexHeight(int gx, int gy) const
{
	constexpr int s = kGrid - 1;
	const int cx = floorDiv(gx, s), cy = floorDiv(gy, s);
	const int ix = gx - cx * s, iy = gy - cy * s;
	for (int dx = 0; dx <= (ix == 0 ? 1 : 0); ++dx)  // on a cell edge the vertex is also the neighbour's last
		for (int dy = 0; dy <= (iy == 0 ? 1 : 0); ++dy)
			if (auto it = cells_.find(cellKey(cx - dx, cy - dy)); it != cells_.end())
				return it->second.h[(iy + dy * s) * kGrid + ix + dx * s];
	return std::nullopt;
}

std::vector<float> Terrain::heightGrid(int gx0, int gy0, int n) const
{
	constexpr int s = kGrid - 1;
	// The cells the vertices read: their own, and the west / south neighbour on a cell edge.
	const int cx0 = floorDiv(gx0, s) - 1, cy0 = floorDiv(gy0, s) - 1;
	const int cw = floorDiv(gx0 + n - 1, s) - cx0 + 1, ch = floorDiv(gy0 + n - 1, s) - cy0 + 1;
	std::vector<const Cell*> cells(size_t(cw) * size_t(ch), nullptr);
	for (int j = 0; j < ch; ++j)
		for (int i = 0; i < cw; ++i)
			if (auto it = cells_.find(cellKey(cx0 + i, cy0 + j)); it != cells_.end())
				cells[size_t(j) * size_t(cw) + size_t(i)] = &it->second;
	std::vector<float> out(size_t(n) * size_t(n), std::numeric_limits<float>::quiet_NaN());
	for (int y = 0; y < n; ++y) {
		const int gy = gy0 + y, cy = floorDiv(gy, s), iy = gy - cy * s;
		for (int x = 0; x < n; ++x) {
			const int gx = gx0 + x, cx = floorDiv(gx, s), ix = gx - cx * s;
			float& o = out[size_t(y) * size_t(n) + size_t(x)];
			for (int dx = 0; dx <= (ix == 0 ? 1 : 0) && std::isnan(o); ++dx)  // vertexHeight's order
				for (int dy = 0; dy <= (iy == 0 ? 1 : 0) && std::isnan(o); ++dy)
					if (const Cell* c = cells[size_t(cy - dy - cy0) * size_t(cw) + size_t(cx - dx - cx0)])
						o = c->h[(iy + dy * s) * kGrid + ix + dx * s];
		}
	}
	return out;
}

std::optional<float> Terrain::cellWater(int x, int y) const
{
	auto it = water_.find(cellKey(x, y));
	if (it == water_.end())
		return defaultWater_;
	if (it->second && *it->second >= kWaterDefault)
		return defaultWater_;
	if (it->second && *it->second >= kWaterNone)
		return std::nullopt;
	return it->second;
}

std::optional<float> Terrain::water(float x, float y) const
{
	return cellWater(static_cast<int>(std::floor(x / kCellSize)), static_cast<int>(std::floor(y / kCellSize)));
}

std::optional<std::array<float, 2>> Terrain::heightRange(int x, int y, int n) const
{
	std::optional<std::array<float, 2>> r;
	for (int cx = x; cx < x + n; ++cx)
		for (int cy = y; cy < y + n; ++cy)
			if (auto it = cells_.find(cellKey(cx, cy)); it != cells_.end()) {
				auto [lo, hi] = std::ranges::minmax(it->second.h);
				if (const auto w = cellWater(cx, cy))
					lo = std::max(lo, std::min(*w, hi)), hi = std::max(hi, *w);
				r = r ? std::array<float, 2>{std::min((*r)[0], lo), std::max((*r)[1], hi)} : std::array<float, 2>{lo, hi};
			}
	return r;
}

uint64_t Terrain::cellHash(int x, int y) const
{
	auto it = cells_.find(cellKey(x, y));
	Fnv h;
	h.add(it == cells_.end() ? uint64_t{0} : it->second.hash);
	const auto w = cellWater(x, y);
	h.add(w.has_value()).add(w.value_or(0.0f));
	return h.h;
}

}
