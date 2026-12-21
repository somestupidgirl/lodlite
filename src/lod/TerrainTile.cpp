#include "TerrainTile.h"

#include "MeshSimplify.h"
#include "Nif.h"
#include "ObjectChunk.h"
#include "vfs/AssetSource.h"
#include "util/Parallel.h"

#include <algorithm>
#include <format>
#include <cmath>
#include <limits>
#include <map>
#include <tuple>
#include <stdexcept>

namespace lodlite::lod {

namespace {
	using world::Terrain;
	constexpr int kCellSteps = Terrain::kGrid - 1;  // lattice steps per cell

	// Grid vertex indices around the edge, counter-clockwise seen from above.
	std::vector<uint32_t> edgeLoop(int r)
	{
		const int n = r + 1;
		std::vector<uint32_t> loop;
		loop.reserve(size_t(4 * r));
		for (int i = 0; i < r; ++i)
			loop.push_back(uint32_t(i));
		for (int j = 0; j < r; ++j)
			loop.push_back(uint32_t(j * n + r));
		for (int i = r; i > 0; --i)
			loop.push_back(uint32_t(r * n + i));
		for (int j = r; j > 0; --j)
			loop.push_back(uint32_t(j * n));
		return loop;
	}

	// Error-driven simplification of the surface; keeps the edge loop to the edge vertices that
	// remain (the simplifier moves an edge vertex only along the edge, so their order holds).
	void simplify(TerrainTile& tile, std::vector<uint32_t>& loop, float maxError)
	{
		auto s = simplifyMesh(tile.positions, tile.triangles, maxError, false);
		std::vector<std::array<float, 3>> positions;
		positions.reserve(s.source.size());
		for (const uint32_t v : s.source)
			positions.push_back(tile.positions[v]);
		tile.positions = std::move(positions);
		tile.triangles = std::move(s.triangles);
		std::erase_if(loop, [&](uint32_t v) { return s.remap[v] == SimplifiedMesh::kDropped; });
		for (auto& v : loop)
			v = s.remap[v];
	}
}

std::optional<TerrainTile> buildTerrainTile(const Terrain& terrain, int level, int x, int y, const TerrainTileConfig& cfg)
{
	const int r = cfg.resolution, n = r + 1;
	if (r <= 0 || (level * kCellSteps) % r || r % level)
		throw std::invalid_argument("terrain tile resolution must divide the LAND lattice and be a multiple of the level");
	const bool hasLand = terrain.hasLand(x, y, level);
	if (!hasLand && !terrain.hasWater(x, y, level))
		return std::nullopt;
	const float fallback = terrain.defaultHeight().value_or(0.0f);
	if (!hasLand) {
		// Water-only node (no LAND records, explicit water CELLs): minimal flat seabed quad + skirts
		// so the engine renders the water shapes without needing an external xLODGen .btr.
		TerrainTile tile;
		const float size = float(level) * Terrain::kCellSize;
		for (int cy = 0; cy < level; ++cy)
			for (int cx = 0; cx < level; ++cx) {
				if (!terrain.hasCell(x + cx, y + cy))
					continue;
				if (const auto w = terrain.cellWater(x + cx, y + cy); w && fallback < *w)
					tile.water.push_back({cx, cy, *w});
			}
		if (tile.water.empty())
			return std::nullopt;
		tile.defaultHeightVertices = 4;
		tile.positions = {
			{0.0f, 0.0f, fallback},
			{size, 0.0f, fallback},
			{size, size, fallback},
			{0.0f, size, fallback},
		};
		tile.triangles = {{0, 1, 3}, {1, 2, 3}};
		tile.surfaceVertices = 4;
		const float depth = cfg.skirtDepth;
		for (uint32_t v = 0; v < 4; ++v) {
			auto p = tile.positions[v];
			p[2] -= depth;
			tile.positions.push_back(p);
		}
		for (uint32_t e = 0; e < 4; ++e) {
			const uint32_t f = (e + 1) % 4;
			tile.triangles.push_back({e, 4 + e, f});
			tile.triangles.push_back({f, 4 + e, 4 + f});
		}
		return tile;
	}
	const int k = level * kCellSteps / r;  // lattice steps per grid step
	TerrainTile tile;
	tile.positions.reserve(size_t(n) * n + size_t(4 * r));
	tile.triangles.reserve(size_t(2) * r * r + size_t(8 * r));
	for (int j = 0; j < n; ++j)
		for (int i = 0; i < n; ++i) {
			const auto h = terrain.vertexHeight(x * kCellSteps + i * k, y * kCellSteps + j * k);
			tile.defaultHeightVertices += !h;
			tile.positions.push_back({float(i * k) * Terrain::kStep, float(j * k) * Terrain::kStep, h.value_or(fallback)});
			if (i < r && j < r) {
				const uint32_t a = uint32_t(j * n + i);
				tile.triangles.push_back({a, a + 1, a + uint32_t(n)});
				tile.triangles.push_back({a + 1, a + uint32_t(n) + 1, a + uint32_t(n)});
			}
		}

	const int perCell = r / level;  // grid steps per cell
	for (int cy = 0; cy < level; ++cy)
		for (int cx = 0; cx < level; ++cx) {
			const auto w = terrain.cellWater(x + cx, y + cy);
			if (!w)
				continue;
			float lowest = std::numeric_limits<float>::max();  // of the grid vertices on and inside the cell
			for (int j = cy * perCell; j <= (cy + 1) * perCell; ++j)
				for (int i = cx * perCell; i <= (cx + 1) * perCell; ++i)
					lowest = std::min(lowest, tile.positions[size_t(j) * n + i][2]);
			if (lowest < *w)
				tile.water.push_back({cx, cy, *w});
		}

	// Skirts: as deep as the most an edge vertex of the full grid sits off the line through its
	// neighbours (what a neighbour on a coarser lattice cuts off), plus what simplification lets
	// this edge and a neighbour's one level coarser move (error + 2 x error), plus margin; at least
	// cfg.skirtDepth.
	auto loop = edgeLoop(r);
	const size_t m = loop.size();
	const float maxError = cfg.maxError.value_or(kTerrainErrorPerLevel * float(level));
	float depth = 0;
	for (size_t e = 0; e < m; ++e) {
		const float prev = tile.positions[loop[(e + m - 1) % m]][2], next = tile.positions[loop[(e + 1) % m]][2];
		depth = std::max(depth, std::abs(tile.positions[loop[e]][2] - (prev + next) * 0.5f));
	}
	depth = std::max(cfg.skirtDepth, depth + 3 * maxError + 32.0f);
	if (maxError > 0)
		simplify(tile, loop, maxError);
	tile.surfaceVertices = tile.positions.size();

	const uint32_t base = uint32_t(tile.surfaceVertices);
	for (uint32_t v : loop) {
		auto p = tile.positions[v];
		p[2] -= depth;
		tile.positions.push_back(p);
	}
	for (size_t e = 0; e < loop.size(); ++e) {
		const size_t f = (e + 1) % loop.size();
		tile.triangles.push_back({loop[e], base + uint32_t(e), loop[f]});
		tile.triangles.push_back({loop[f], base + uint32_t(e), base + uint32_t(f)});
	}

	return tile;
}

namespace {
	// <world>\<world>.<level>.<x>.<y>: the tile's mesh and textures share it.
	std::string tileStem(std::string_view world, int level, int x, int y, std::string_view season)
	{
		return season.empty() ? std::format("{}\\{}.{}.{}.{}", vfs::normalizePath(world), world, level, x, y)
							  : std::format("{}\\{}.{}.{}.{}.{}", vfs::normalizePath(world), world, level, x, y, season);
	}
}

std::string terrainTilePath(std::string_view world, int level, int x, int y, std::string_view season)
{
	return "meshes\\terrain\\" + tileStem(world, level, x, y, season) + ".btr";
}

std::string terrainTexturePath(std::string_view world, int level, int x, int y, bool normal, std::string_view season)
{
	return "textures\\terrain\\" + tileStem(world, level, x, y, season) + (normal ? "_n.dds" : ".dds");
}

std::vector<uint8_t> writeTerrainTile(const TerrainTile& tile, std::string_view world, int level, int x, int y, std::string_view season)
{
	const float size = float(level) * Terrain::kCellSize;
	nif::TerrainLod out;
	out.scale = float(level);
	out.positions = tile.positions;
	out.triangles = tile.triangles;
	out.uvs.reserve(tile.positions.size());
	for (const auto& p : tile.positions)
		out.uvs.push_back({p[0] / size, 1.0f - p[1] / size});
	out.diffuse = terrainTexturePath(world, level, x, y, false, season);
	out.normal = terrainTexturePath(world, level, x, y, true, season);

	// As xLODGen: at level 4 one shape per water height, each cell its own segment; above, one shape.
	const bool perCell = chunkSegmentCount(level) > 1;
	std::map<float, std::vector<TerrainWaterCell>> groups;
	for (const auto& w : tile.water)
		groups[perCell ? w.height : 0.0f].push_back(w);
	for (const auto& [key, cells] : groups) {
		nif::TerrainLodWater shape;
		std::map<std::tuple<int, int, float>, uint32_t> corners;  // shared between cells at one height
		const auto corner = [&](int cx, int cy, float h) {
			const auto [it, added] = corners.try_emplace({cx, cy, h}, uint32_t(shape.positions.size()));
			if (added)
				shape.positions.push_back({float(cx) * Terrain::kCellSize, float(cy) * Terrain::kCellSize, h});
			return it->second;
		};
		for (const auto& c : cells) {
			const uint32_t a = corner(c.x, c.y, c.height), b = corner(c.x + 1, c.y, c.height), d = corner(c.x, c.y + 1, c.height),
						   e = corner(c.x + 1, c.y + 1, c.height);
			shape.triangles.push_back({a, b, d});
			shape.triangles.push_back({b, e, d});
			if (perCell)
				shape.segments.insert(shape.segments.end(), 2, uint32_t(c.x * level + c.y));
		}
		out.water.push_back(std::move(shape));
	}
	return nif::writeTerrainLod(out);
}

std::optional<TerrainTile> readTerrainTile(const std::vector<uint8_t>& bytes)
{
	auto meshes = nif::readMeshes(bytes);
	if (!meshes)
		return std::nullopt;
	TerrainTile tile;
	bool land = false;
	for (auto& m : *meshes)
		if (!land && vfs::normalizePath(m.name) == "land") {
			land = true;
			tile.positions = std::move(m.positions);
			tile.triangles = std::move(m.triangles);
			tile.surfaceVertices = tile.positions.size();
		} else if (m.material.shader == nif::Material::Shader::None)  // water: no shader property (the engine gives it the world's water)
			for (const auto& t : m.triangles) {  // water: two triangles per cell
				const auto &p = m.positions[t[0]], &q = m.positions[t[1]], &r = m.positions[t[2]];
				const auto cell = [](float a, float b, float c) { return int(std::floor((a + b + c) / 3 / Terrain::kCellSize)); };
				const int cx = cell(p[0], q[0], r[0]), cy = cell(p[1], q[1], r[1]);
				if (std::ranges::none_of(tile.water, [&](const TerrainWaterCell& w) { return w.x == cx && w.y == cy; }))
					tile.water.push_back({cx, cy, p[2]});
			}
	if (!land)
		return std::nullopt;
	return tile;
}

std::vector<HeightError> heightErrors(const Terrain& terrain, int level, int x, int y, const std::vector<std::array<float, 3>>& positions,
	const std::vector<std::array<uint32_t, 3>>& triangles)
{
	const int n = level * kCellSteps + 1;
	constexpr float kNone = std::numeric_limits<float>::quiet_NaN();
	std::vector<float> surface(size_t(n) * n, kNone);
	for (const auto& t : triangles) {
		const auto &a = positions[t[0]], &b = positions[t[1]], &c = positions[t[2]];
		const float area = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);
		if (std::abs(area) < 1.0f)  // vertical (skirt) or degenerate
			continue;
		const auto lat = [](float v) { return v / Terrain::kStep; };
		const int i0 = std::max(0, int(std::ceil(lat(std::min({a[0], b[0], c[0]})) - 1e-3f))), i1 = std::min(n - 1, int(std::floor(lat(std::max({a[0], b[0], c[0]})) + 1e-3f)));
		const int j0 = std::max(0, int(std::ceil(lat(std::min({a[1], b[1], c[1]})) - 1e-3f))), j1 = std::min(n - 1, int(std::floor(lat(std::max({a[1], b[1], c[1]})) + 1e-3f)));
		for (int j = j0; j <= j1; ++j)
			for (int i = i0; i <= i1; ++i) {
				float& s = surface[size_t(j) * n + i];
				if (!std::isnan(s))
					continue;
				const float px = i * Terrain::kStep, py = j * Terrain::kStep;
				const float wa = ((b[0] - px) * (c[1] - py) - (c[0] - px) * (b[1] - py)) / area;
				const float wb = ((c[0] - px) * (a[1] - py) - (a[0] - px) * (c[1] - py)) / area;
				const float wc = 1.0f - wa - wb;
				constexpr float eps = -1e-4f;
				if (wa >= eps && wb >= eps && wc >= eps)
					s = wa * a[2] + wb * b[2] + wc * c[2];
			}
	}
	std::vector<HeightError> errors;
	for (int j = 0; j < n; ++j)
		for (int i = 0; i < n; ++i)
			if (const auto h = terrain.vertexHeight(x * kCellSteps + i, y * kCellSteps + j)) {
				const float s = surface[size_t(j) * n + i];
				errors.push_back({x * kCellSteps + i, y * kCellSteps + j, std::isnan(s) ? std::nullopt : std::optional<float>(s - *h)});
			}
	return errors;
}

std::vector<std::vector<TerrainTile>> readTerrainLodBeyondLand(const vfs::AssetSource& assets, std::string_view world, const LodSettings& tree, const world::Terrain& terrain,
	unsigned threads)
{
	std::vector<std::vector<TerrainTile>> out;
	bool any = false;
	for (int level = tree.maxLevel; level >= tree.minLevel; level /= 2) {
		std::vector<std::array<int, 2>> nodes;
		for (int y = tree.swY; y < tree.swY + tree.stride; y += level)
			for (int x = tree.swX; x < tree.swX + tree.stride; x += level) {
				bool beyond = false;
				for (int cy = y; cy < y + level && !beyond; ++cy)
					for (int cx = x; cx < x + level && !beyond; ++cx)
						beyond = !terrain.hasLand(cx, cy);
				if (beyond)
					nodes.push_back({x, y});
			}
		std::vector<std::optional<TerrainTile>> read(nodes.size());
		parallelFor(nodes.size(), threads, [&](size_t k) {
			const auto [x, y] = nodes[k];
			if (const auto bytes = assets.read(terrainTilePath(world, level, x, y)))
				if ((read[k] = readTerrainTile(*bytes)))
					for (auto& p : read[k]->positions)
						p[0] += x * world::Terrain::kCellSize, p[1] += y * world::Terrain::kCellSize;
		});
		auto& tiles = out.emplace_back();
		for (auto& t : read)
			if (t)
				tiles.push_back(std::move(*t));
		any |= !tiles.empty();
	}
	if (!any)
		out.clear();
	return out;
}

}
