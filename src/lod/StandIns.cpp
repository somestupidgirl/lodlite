#include "StandIns.h"
#include "util/Files.h"
#include "util/Text.h"

#include "world/Builder.h"

#include <algorithm>
#include <charconv>
#include <format>
#include "Nif.h"
#include <unordered_map>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	float dist2Pos(const std::array<float, 3>& a, const std::array<float, 3>& b)
	{
		float d = 0;
		for (int k = 0; k < 3; ++k)
			d += (a[k] - b[k]) * (a[k] - b[k]);
		return d;
	}

	// Cells whose stand-in model is on disk ("<x>.<y>.nif" in the world's folder), sorted.
	std::vector<std::pair<int, int>> standInCellsOnDisk(const fs::path& out, std::string_view world)
	{
		std::vector<std::pair<int, int>> cells;
		std::error_code ec;
		for (auto& e : fs::directory_iterator(out / standInFolder(world), ec)) {
			const std::string n = pathU8(e.path().stem());  // "<x>.<y>"
			const size_t dot = n.find('.');
			int x = 0, y = 0;
			if (e.path().extension() != ".nif" || dot == std::string::npos)
				continue;
			const auto rx = std::from_chars(n.data(), n.data() + dot, x);
			const auto ry = std::from_chars(n.data() + dot + 1, n.data() + n.size(), y);
			if (rx.ec == std::errc{} && rx.ptr == n.data() + dot && ry.ec == std::errc{} && ry.ptr == n.data() + n.size())
				cells.emplace_back(x, y);
		}
		std::ranges::sort(cells);
		return cells;
	}

	// Natural ground/cliff/rock clutter inside a walled-city child worldspace: the parent
	// worldspace already renders its own full-detail exterior terrain and rocks along the city
	// walls, while child-world copies sit at slightly different spots and protrude through the
	// walls as blurry low-res LOD blobs when attached as close-up stand-ins. Keeps city trees
	// (landscape\trees\) and unique landmarks (landscape\unique\) untouched.
	bool isChildLandscapeGround(std::string_view path)
	{
		if (path.empty())
			return false;
		const std::string p = vfs::normalizePath(path);
		auto has = [&](std::string_view sub) {
			return p.starts_with(sub) || p.find(sub) != std::string::npos &&
				(p.starts_with("meshes\\" + std::string(sub)) || p.find("\\" + std::string(sub)) != std::string::npos);
		};
		return has("landscape\\rocks\\") || has("landscape\\mountains\\") ||
			has("landscape\\dirtcliffs\\") || has("landscape\\tundra\\") ||
			has("landscape\\snowdrifts\\") || has("landscape\\ice\\");
	}

	bool fromChild(const RefOutcome& o, const world::Worldspace* parent, const ParentLodStandIns& ps)
	{
		return o.world && o.world != parent && o.ref && o.base &&
			!isChildRoadModel(o.base->model) && !isChildLodProxyModel(o.base->model) &&
			!isChildLandscapeGround(o.base->model) && !ps.contains(*o.ref, *o.base);
	}

	constexpr float kCell = 4096.0f;
	constexpr float kStandInGridCell = 512.0f;

	uint64_t gridKey(int gx, int gy)
	{
		return (uint64_t{static_cast<uint32_t>(gx)} << 32) | static_cast<uint32_t>(gy);
	}

	std::pair<int, int> gridCell(const std::array<float, 3>& pos)
	{
		return {static_cast<int>(std::floor(pos[0] / kStandInGridCell)), static_cast<int>(std::floor(pos[1] / kStandInGridCell))};
	}
}

ParentLodStandIns::ParentLodStandIns(const world::WorldModel& model, const world::Worldspace* parent)
{
	if (!parent)
		return;
	for (auto& [id, r] : parent->refs) {
		auto b = model.bases.find(r.base);
		if (b == model.bases.end() || isTwinMarkerModel(b->second.model))
			continue;
		Entry e;
		e.pos = r.pos;
		e.rotZ = r.rot[2];
		e.stem = twinModelStem(b->second.model);
		e.normStem = normTwinStem(e.stem);
		e.box = worldBounds(b->second, r);
		e.maxExtent = e.box.maxExtent();
		e.alwaysPresent = r.alwaysPresent();
		const auto [gx, gy] = gridCell(r.pos);
		grid_[gridKey(gx, gy)].push_back(std::move(e));
	}
	for (const auto& rr : parent->replacedRefs) {
		auto b = model.bases.find(rr.base);
		if (b == model.bases.end() || isTwinMarkerModel(b->second.model))
			continue;
		Entry e;
		e.pos = rr.pos;
		e.stem = twinModelStem(b->second.model);
		e.normStem = normTwinStem(e.stem);
		e.alwaysPresent = false;
		const auto [gx, gy] = gridCell(rr.pos);
		grid_[gridKey(gx, gy)].push_back(std::move(e));
	}
}

bool ParentLodStandIns::contains(const world::Placement& ref, const world::BaseObject& base) const
{
	if (isTwinMarkerModel(base.model))
		return false;
	const std::string st = twinModelStem(base.model);
	const std::string nst = normTwinStem(st);
	const std::string stLod = st + "lod";
	const std::string stULod = st + "_lod";
	const WorldBox cbox = worldBounds(base, ref);
	const float cmax = cbox.maxExtent();
	const auto [gx, gy] = gridCell(ref.pos);
	for (int dx = -1; dx <= 1; ++dx)
		for (int dy = -1; dy <= 1; ++dy) {
			const auto it = grid_.find(gridKey(gx + dx, gy + dy));
			if (it == grid_.end())
				continue;
			for (const auto& e : it->second) {
				const float d2 = dist2Pos(e.pos, ref.pos);
				if (d2 > 384.0f * 384.0f)
					continue;
				// 0. Exact same stem within 32 u of any parent ref (including disabled/deleted/replaced):
				// never project a forgotten child-world backdrop twin over a modded parent cell.
				if (d2 <= 32.0f * 32.0f && e.stem == st)
					return true;
				if (!e.alwaysPresent)
					continue;
				// 1. Vanilla "<stem>LOD" and "<stem>_LOD" parent stand-ins (Whiterun & Solitude buildings).
				if (e.stem == stLod || e.stem == stULod) {
					const float lim = std::clamp(0.25f * std::max(cmax, e.maxExtent), 64.0f, 128.0f);
					const float dyaw = yawDiffDeg(ref.rot[2], e.rotZ);
					if (d2 <= lim * lim && (dyaw <= 25.0f || std::abs(dyaw - 180.0f) <= 25.0f))
						return true;
				}
				// 2. Same or exterior/interior/city normalized stem (<= 32 u, or nudged <= 384 u with >= 50% 3D OBND overlap).
				if (e.stem == st || e.normStem == nst) {
					const float lim = std::clamp(0.25f * std::max(cmax, e.maxExtent), 32.0f, 384.0f);
					if (d2 <= lim * lim && yawDiffDeg(ref.rot[2], e.rotZ) <= 25.0f) {
						if (d2 <= 32.0f * 32.0f)
							return true;
						if (cbox.valid && e.box.valid && boxCoverage(cbox, e.box, 0.0f) >= 0.50f)
							return true;
					}
				}
				// 3. Same-origin different-stem twin (<= 16 u): symmetric >= 70% 3D OBND coverage,
				// or one-way >= 70% inside a parent "*lod*" stand-in block.
				if (d2 <= 16.0f * 16.0f && cbox.valid && e.box.valid && boxCoverage(cbox, e.box, 32.0f) >= 0.70f) {
					if (boxCoverage(e.box, cbox, 32.0f) >= 0.70f || e.stem.find("lod") != std::string::npos)
						return true;
				}
			}
		}
	return false;
}

namespace {
	// Slot 2 and the lighting effects (passthru shapes, tree billboards), so a stand-in draws as the chunk does.
	void copyLighting(nif::LodShape& s, const nif::LodShape& src)
	{
		s.glow = src.glow;
		s.softLighting = src.softLighting;
		s.rimPower = src.rimPower;
	}
}

std::vector<nif::LodShape> childWorldGeometry(const std::vector<nif::LodShape>& chunk, const ChunkStats& stats,
	const world::Worldspace* parent, const ParentLodStandIns& parentStandIns)
{
	// Per chunk shape, the vertex ranges of child refs.
	std::vector<std::vector<std::pair<uint32_t, uint32_t>>> ranges(chunk.size());
	for (auto& o : stats.outcomes)
		if (o.kind == RefOutcome::Kind::Built && fromChild(o, parent, parentStandIns))
			for (auto& sp : o.spans)
				ranges[sp.shape].push_back({sp.first, sp.first + sp.count});

	std::vector<nif::LodShape> out;
	for (size_t si = 0; si < chunk.size(); ++si) {
		if (ranges[si].empty())
			continue;
		const auto& src = chunk[si];
		std::vector<int32_t> keep(src.positions.size(), -1);
		for (auto [a, b] : ranges[si])
			for (uint32_t v = a; v < b; ++v)
				keep[v] = 0;
		nif::LodShape s;
		s.name = src.name;
		s.diffuse = src.diffuse;
		s.normal = src.normal;
		s.glow = src.glow;
		s.softLighting = src.softLighting;
		s.rimPower = src.rimPower;
		s.clampMode = src.clampMode;
		s.noSpecular = src.noSpecular;
		s.flags1 = src.flags1;
		s.flags2 = src.flags2;
		copyLighting(s, src);
		for (size_t v = 0; v < keep.size(); ++v)
			if (keep[v] == 0) {
				keep[v] = static_cast<int32_t>(s.positions.size());
				s.positions.push_back(src.positions[v]);
				s.normals.push_back(src.normals[v]);
				s.uvs.push_back(src.uvs[v]);
				if (v < src.colors.size())
					s.colors.push_back(src.colors[v]);
			}
		for (size_t t = 0; t < src.triangles.size(); ++t) {
			auto& tri = src.triangles[t];
			if (keep[tri[0]] < 0 || keep[tri[1]] < 0 || keep[tri[2]] < 0)
				continue;
			s.triangles.push_back({uint32_t(keep[tri[0]]), uint32_t(keep[tri[1]]), uint32_t(keep[tri[2]])});
			s.segments.push_back(t < src.segments.size() ? src.segments[t] : 0);
		}
		if (!s.triangles.empty())
			out.push_back(std::move(s));
	}
	return out;
}

std::vector<TreeInstance> childWorldTrees(const ChunkStats& stats, const world::Worldspace* parent, const ParentLodStandIns& parentStandIns)
{
	std::vector<TreeInstance> r;
	for (auto& t : stats.trees)
		if (t.outcome < stats.outcomes.size() && fromChild(stats.outcomes[t.outcome], parent, parentStandIns))
			r.push_back(t);
	return r;
}

std::string standInFolder(std::string_view world)
{
	return std::format("meshes\\lodlite\\standins\\{}", world);
}

std::string standInModelPath(std::string_view world, int x, int y)
{
	return std::format("{}\\{}.{}.nif", standInFolder(world), x, y);
}

std::array<float, 3> standInOrigin(int x, int y)
{
	return {(x + 0.5f) * kCell, (y + 0.5f) * kCell, 0.0f};
}

void removeStandInModels(const fs::path& out, std::string_view world, int cx, int cy)
{
	std::error_code ec;
	for (int i = 0; i < 4; ++i)
		for (int j = 0; j < 4; ++j)
			fs::remove(out / standInModelPath(world, cx + i, cy + j), ec);
}

size_t writeStandInModels(const fs::path& out, std::string_view world, int cx, int cy, const std::vector<nif::LodShape>& shapes)
{
	removeStandInModels(out, world, cx, cy);
	// Split by segment (cell), compacting vertices per cell.
	std::map<uint8_t, std::vector<nif::LodShape>> cells;
	for (auto& src : shapes) {
		std::map<uint8_t, std::pair<nif::LodShape, std::vector<int32_t>>> parts;
		for (size_t t = 0; t < src.triangles.size(); ++t) {
			const uint8_t seg = t < src.segments.size() ? src.segments[t] : 0;
			auto [it, fresh] = parts.try_emplace(seg);
			auto& [s, remap] = it->second;
			if (fresh) {
				s.name = src.name;
				s.diffuse = src.diffuse;
				s.normal = src.normal;
				s.flags1 = src.flags1;
				s.flags2 = src.flags2;
				copyLighting(s, src);
				remap.assign(src.positions.size(), -1);
			}
			std::array<uint32_t, 3> tri;
			for (int k = 0; k < 3; ++k) {
				const uint32_t v = src.triangles[t][k];
				if (remap[v] < 0) {
					remap[v] = static_cast<int32_t>(s.positions.size());
					s.positions.push_back(src.positions[v]);
					s.normals.push_back(src.normals[v]);
					s.uvs.push_back(src.uvs[v]);
					if (v < src.colors.size())
						s.colors.push_back(src.colors[v]);
				}
				tri[k] = static_cast<uint32_t>(remap[v]);
			}
			s.triangles.push_back(tri);
		}
		for (auto& [seg, p] : parts)
			cells[seg].push_back(std::move(p.first));
	}
	for (auto& [seg, list] : cells) {
		const int x = cx + seg / 4, y = cy + seg % 4;
		const fs::path file = out / standInModelPath(world, x, y);
		replaceFile(file, nif::writeStaticModel(list, standInOrigin(x, y), std::format("lodlite standin {} {},{}", world, x, y)));
	}
	return cells.size();
}

std::string standInListPath(std::string_view world)
{
	return std::format("lodlite\\{}.standins", world);
}

StandInList writeStandInList(const fs::path& out, std::string_view world)
{
	StandInList res;
	const auto cells = standInCellsOnDisk(out, world);
	res.cells = cells.size();
	const fs::path file = out / standInListPath(world);
	std::error_code ec;
	if (cells.empty()) {
		res.written = fs::remove(file, ec);
		return res;
	}
	std::string text = std::format("{}\n", kStandInListHeader);
	for (auto [x, y] : cells)
		text += std::format("{} {}\n", x, y);
	if (readText(file) == text)
		return res;
	replaceFile(file, text);
	res.written = true;
	return res;
}

bool standInListCurrent(const fs::path& out, std::string_view world)
{
	std::error_code ec;
	return fs::exists(out / standInListPath(world), ec) || standInCellsOnDisk(out, world).empty();
}

bool removeStandInPlugin(const fs::path& out)
{
	std::error_code ec;
	const bool plugin = fs::remove(out / std::string(world::kLodlitePluginName), ec);
	fs::remove(out / "lodlite" / "standins.ids", ec);
	return plugin;
}

}
