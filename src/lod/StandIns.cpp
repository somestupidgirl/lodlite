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
	std::string modelStem(const std::string& path)
	{
		std::string s = path;
		const size_t slash = s.find_last_of("\\/");
		if (slash != std::string::npos)
			s = s.substr(slash + 1);
		if (const size_t dot = s.rfind('.'); dot != std::string::npos)
			s.resize(dot);
		return lower(s);
	}

	float dist2(const world::Placement& a, const world::Placement& b)
	{
		float d = 0;
		for (int k = 0; k < 3; ++k)
			d += (a.pos[k] - b.pos[k]) * (a.pos[k] - b.pos[k]);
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

	bool fromChild(const RefOutcome& o, const world::Worldspace* parent, const ParentLodStandIns& ps)
	{
		return o.world && o.world != parent && o.ref && o.base && !ps.contains(*o.ref, *o.base);
	}

	constexpr float kCell = 4096.0f;
}

ParentLodStandIns::ParentLodStandIns(const world::WorldModel& model, const world::Worldspace* parent)
{
	for (auto& [id, r] : parent->refs)
		if (r.alwaysPresent())
			if (auto b = model.bases.find(r.base); b != model.bases.end() && !b->second.model.empty())
				byStem_.emplace(modelStem(b->second.model), &r);
}

bool ParentLodStandIns::contains(const world::Placement& ref, const world::BaseObject& base) const
{
	if (base.model.empty())
		return false;
	const std::string stem = modelStem(base.model);
	auto [lo, hi] = byStem_.equal_range(stem + "lod");
	if (std::any_of(lo, hi, [&](auto& e) { return dist2(*e.second, ref) < 64.0f * 64.0f; }))
		return true;
	// Also omit child-world refs duplicating a parent full model within 32 units (e.g. city
	// gates/walls slightly nudged between Tamriel and WhiterunWorld by city overhauls).
	auto [flo, fhi] = byStem_.equal_range(stem);
	return std::any_of(flo, fhi, [&](auto& e) { return dist2(*e.second, ref) < 32.0f * 32.0f; });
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
