#include "ObjectChunk.h"
#include "ImageIo.h"
#include "util/Files.h"
#include "util/Text.h"

#include "LodCover.h"
#include "ModelShapes.h"

#include "esp/Format.h"

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <utility>
#include <format>
#include <unordered_map>

namespace lodlite::lod {

namespace {
	constexpr float kCell = 4096.0f;

	// LOD shader flags, as in the engine-format chunks.
	constexpr uint32_t kObjFlags1 = 0x80000300;   // ZBuffer_Test | Receive_Shadows | Cast_Shadows
	constexpr uint32_t kObjFlags2 = 0x00000025;   // ZBuffer_Write | LOD_Objects | Vertex_Colors
	constexpr uint32_t kPassFlags1 = 0x80000000;  // ZBuffer_Test
	constexpr uint32_t kPassFlags2 = 0x00000021;  // ZBuffer_Write | Vertex_Colors
	// passthru shapes (ShapeTokens) keep their own flags less those needing data a LOD shape does not
	// carry. SLSF1: Skinned, Temp_Refraction, Environment_Mapping, Facegen_Detail_Map, Parallax,
	// Model_Space_Normals, Landscape, Refraction, Fire_Refraction, Eye_Environment_Mapping,
	// FaceGen_RGB_Tint, Multiple_Textures, Parallax_Occlusion. SLSF2: LOD_Landscape,
	// Multi_Index_Snow, Wireframe, Weapon_Blood, Cloud_LOD (and Glow_Map without a slot 2 texture).
	constexpr uint32_t kPassthruDrop1 = 0x00000002 | 0x00000004 | 0x00000080 | 0x00000400 | 0x00000800 | 0x00001000 | 0x00004000 | 0x00008000 |
		0x00010000 | 0x00020000 | 0x00200000 | 0x01000000 | 0x10000000;
	constexpr uint32_t kPassthruDrop2 = 0x00000002 | 0x00000200 | 0x00010000 | 0x00020000 | 0x00100000;
	constexpr uint32_t kGlowMap2 = 0x00000040;

	Mat3 mul(const Mat3& a, const Mat3& b)
	{
		Mat3 r{};
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				for (int k = 0; k < 3; ++k)
					r[i][j] += a[i][k] * b[k][j];
		return r;
	}

	Mat3 axis(int a, float t)
	{
		const float c = std::cos(t), s = std::sin(t);
		switch (a) {
		case 0: return {{{1, 0, 0}, {0, c, -s}, {0, s, c}}};
		case 1: return {{{c, 0, s}, {0, 1, 0}, {-s, 0, c}}};
		default: return {{{c, -s, 0}, {s, c, 0}, {0, 0, 1}}};
		}
	}

	std::array<float, 3> apply(const Mat3& m, const std::array<float, 3>& v)
	{
		return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
			m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
			m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
	}

	// Normals for meshes that have none: area-weighted face normals.
	// True when every point of the triangle lies kGroundClipDepth under the ground or kWaterClipDepth
	// under the water surface: sampled on a
	// barycentric grid about every 256 units, so a long triangle over a ridge is not cut.
	bool buriedTriangle(const world::Terrain& terrain, const std::array<float, 3>& a, const std::array<float, 3>& b, const std::array<float, 3>& c)
	{
		auto len = [](const std::array<float, 3>& p, const std::array<float, 3>& q) { return std::hypot(p[0] - q[0], p[1] - q[1]); };
		const int n = std::clamp(static_cast<int>(std::ceil(std::max({len(a, b), len(b, c), len(c, a)}) / 256.0f)), 1, 32);
		for (int i = 0; i <= n; ++i)
			for (int j = 0; i + j <= n; ++j) {
				const float u = float(i) / n, v = float(j) / n, w = 1 - u - v;
				const float x = a[0] * w + b[0] * u + c[0] * v, y = a[1] * w + b[1] * u + c[1] * v, z = a[2] * w + b[2] * u + c[2] * v;
				const auto ground = terrain.height(x, y), water = terrain.water(x, y);
				if (!(ground && z < *ground - kGroundClipDepth) && !(water && z < *water - kWaterClipDepth))
					return false;
			}
		return true;
	}

	std::vector<std::array<float, 3>> faceNormals(const nif::Mesh& m)
	{
		std::vector<std::array<float, 3>> n(m.positions.size(), {0, 0, 0});
		for (auto& t : m.triangles) {
			auto& a = m.positions[t[0]];
			auto& b = m.positions[t[1]];
			auto& c = m.positions[t[2]];
			const float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
			const float vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
			const std::array<float, 3> f{uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx};
			for (auto i : t)
				for (int k = 0; k < 3; ++k) n[i][k] += f[k];
		}
		for (auto& v : n) {
			const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
			v = l > 0 ? std::array<float, 3>{v[0] / l, v[1] / l, v[2] / l} : std::array<float, 3>{0, 0, 1};
		}
		return n;
	}

	bool alphaTested(const nif::Material& m) { return m.hasAlpha && (m.alphaFlags & 0x200); }
}

namespace {
	std::string meshesPath(std::string_view p)
	{
		std::string s = vfs::normalizePath(p);
		return s.starts_with("meshes\\") ? s : "meshes\\" + s;
	}

	// Model family of a LOD model path: file name without folder, extension, CRC and the
	// _lod[_N[variant]] suffix ("mountaincliff02_lod_0l.nif" -> "mountaincliff02").
	std::string lodFamily(std::string_view path)
	{
		std::string s = lower(path.substr(path.find_last_of("\\/") + 1));
		if (s.ends_with(".nif"))
			s.resize(s.size() - 4);
		const size_t lod = s.rfind("_lod");
		if (lod != std::string::npos)
			s.resize(lod);
		if (s.size() > 9 && s[s.size() - 9] == '_' && std::all_of(s.end() - 8, s.end(), [](char c) { return isxdigit(static_cast<unsigned char>(c)); }))
			s.resize(s.size() - 9);  // _<CRC32>
		return s;
	}
}

std::vector<LodModelChoice> chooseLodModelCandidates(const world::BaseObject& base, int levelIdx, const LodModelIndex* lodModels, const vfs::AssetSource& assets)
{
	std::vector<LodModelChoice> out;
	std::unordered_set<std::string> seen;
	auto push = [&](std::string path, const char* source) {
		const std::string key = lower(meshesPath(path));
		if (seen.insert(key).second)
			out.push_back(LodModelChoice{std::move(path), source});
	};

	std::vector<std::string> byName;
	if (lodModels)
		byName = lodModels->findAll(base.model, levelIdx, assets);
	std::vector<std::string> earlierMatches;
	if (lodModels) {
		for (const auto& earlier : base.earlierModels)
			for (auto& e : lodModels->findAll(earlier, levelIdx, assets))
				if (lodModels->fitsEarlier(base.model, earlier, e, assets))
					earlierMatches.push_back(std::move(e));
	}

	const std::string& mnam = base.kind == world::BaseKind::Static ? base.lod[levelIdx] : std::string();
	const bool mnamFits = mnam.empty() || base.earlierModels.empty() || !lodModels ||
		lodModels->fitsEarlier(base.model, base.earlierModels.front(), mnam, assets);
	const bool mnamPresent = !mnam.empty() && mnamFits && assets.stamp(meshesPath(mnam)) != 0;
	const std::string primaryByName = !byName.empty() ? byName.front() : !earlierMatches.empty() ? earlierMatches.front() : std::string();
	// The record's own assignment is the more specific choice when it names the same model
	// family as the file-name match: snow variants (_lod_0l / _lod_0h, light and heavy snow)
	// and a finer level than the numbered files fill in (mountains: level 0 model at LOD4,
	// where the numbered files start at _lod_1). A family that differs is an assignment for a
	// model the record no longer uses: the file-name match wins.
	const bool mnamFirst = mnamPresent && (primaryByName.empty() || lodFamily(mnam) == lodFamily(primaryByName));
	if (mnamFirst)
		push(mnam, "MNAM");
	for (auto& p : byName)
		push(std::move(p), "file name");
	if (mnamPresent && !mnamFirst)
		push(mnam, "MNAM");
	for (auto& e : earlierMatches)
		push(std::move(e), "file name (earlier model)");
	if (out.empty() && !mnam.empty() && mnamFits)
		push(mnam, "MNAM");
	return out;
}

std::optional<LodModelChoice> chooseLodModel(const world::BaseObject& base, int levelIdx, const LodModelIndex* lodModels, const vfs::AssetSource& assets)
{
	auto cands = chooseLodModelCandidates(base, levelIdx, lodModels, assets);
	if (cands.empty())
		return std::nullopt;
	return std::move(cands.front());
}

bool objectLodCandidate(world::BaseKind k)
{
	using B = world::BaseKind;
	return k == B::Static || k == B::MovableStatic || k == B::Tree || k == B::Activator || k == B::Furniture;
}

namespace {
	uint64_t packCell(int x, int y)
	{
		return (uint64_t{static_cast<uint32_t>(x)} << 32) | static_cast<uint32_t>(y);
	}

	uint64_t packCell(std::array<int, 2> c) { return packCell(c[0], c[1]); }

	std::array<int, 2> unpackCell(uint64_t k)
	{
		return {static_cast<int>(static_cast<uint32_t>(k >> 32)), static_cast<int>(static_cast<uint32_t>(k & 0xFFFFFFFFu))};
	}

	// Stray CK/engine origin markers placed at (0, 0, 0) (which sits ~5,900 u above Tamriel ground).
	bool isExactOrigin(const world::Placement& r)
	{
		return std::abs(r.pos[0]) < 1.0f && std::abs(r.pos[1]) < 1.0f && std::abs(r.pos[2]) < 1.0f;
	}
}

bool ChildWorldLod::includes(const world::Placement& r) const
{
	if (isExactOrigin(r))
		return false;
	return cells.empty() || cells.contains(packCell(r.cell()));
}

std::vector<ChildWorldLod> childWorldLod(const world::WorldModel& model, uint32_t worldId)
{
	std::vector<ChildWorldLod> r;
	const auto* parent = model.worlds.contains(worldId) ? &model.worlds.at(worldId) : nullptr;
	if (!parent)
		return r;
	const ParentTwins twins(model, parent, worldRefs(parent, {}), true);
	for (auto& [id, c] : model.children(worldId)) {
		ChildWorldLod w{c};
		// Only merge child worldspaces that share both parent land and parent LOD (walled cities
		// embedded in Tamriel like WhiterunWorld/SolitudeWorld/WindhelmWorld/RiftenWorld). Pocket
		// or quest worlds with their own terrain or zero shared border twins at (0,0) must not
		// project floating mountains/objects into the parent worldspace.
		if ((c->parentFlags & (world::kParentUseLand | world::kParentUseLod)) != (world::kParentUseLand | world::kParentUseLod)) {
			r.push_back(std::move(w));
			continue;
		}
		std::unordered_set<uint64_t> populated;
		std::unordered_set<uint64_t> twinCells;
		for (auto& [rid, p] : c->refs) {
			auto b = model.bases.find(p.base);
			if (b == model.bases.end() || !objectLodCandidate(b->second.kind) || b->second.model.empty() || !p.alwaysPresent())
				continue;
			++w.candidates;
			if (isExactOrigin(p) || isChildLodProxyModel(b->second.model))
				continue;
			const uint64_t ck = packCell(p.cell());
			populated.insert(ck);
			if (twins.contains(&p)) {
				++w.twins;
				twinCells.insert(ck);
			}
		}
		w.merged = w.candidates > 0 && w.twins > 0 && w.twins < w.candidates * kParentCopyShare;
		if (w.merged) {
			// Restrict merged child-world geometry to the 8-connected city footprint reachable from
			// its parent-twin cells so stray mod/CK refs left in disconnected cells (e.g. (0,0)
			// floating thousands of units above Whiterun Tundra) are never projected into the parent.
			std::vector<uint64_t> queue(twinCells.begin(), twinCells.end());
			w.cells = twinCells;
			for (size_t qi = 0; qi < queue.size(); ++qi) {
				const auto [cx, cy] = unpackCell(queue[qi]);
				for (int dx = -1; dx <= 1; ++dx)
					for (int dy = -1; dy <= 1; ++dy) {
						if (dx == 0 && dy == 0)
							continue;
						const uint64_t nk = packCell(cx + dx, cy + dy);
						if (populated.contains(nk) && w.cells.insert(nk).second)
							queue.push_back(nk);
					}
			}
			// Bound the connected footprint to the bounding box of its navmeshed playable cells:
			// walled-city worldspaces only navmesh inside the walls (and city expansions navmesh
			// any new playable districts they add), so un-navmeshed outer backdrop cells placed
			// outside the city walls are not projected over the parent world's exterior.
			if (!c->navmCells.empty()) {
				int minX = INT_MAX, maxX = INT_MIN, minY = INT_MAX, maxY = INT_MIN;
				bool anyNavm = false;
				for (const uint64_t ck : w.cells) {
					if (!c->navmCells.contains(ck))
						continue;
					const auto [cx, cy] = unpackCell(ck);
					minX = std::min(minX, cx), maxX = std::max(maxX, cx);
					minY = std::min(minY, cy), maxY = std::max(maxY, cy);
					anyNavm = true;
				}
				if (anyNavm) {
					std::erase_if(w.cells, [&](uint64_t ck) {
						const auto [cx, cy] = unpackCell(ck);
						return cx < minX || cx > maxX || cy < minY || cy > maxY;
					});
				}
			}
			for (auto& [rid, p] : c->refs) {
				auto b = model.bases.find(p.base);
				if (b == model.bases.end() || !objectLodCandidate(b->second.kind) || b->second.model.empty() || !p.alwaysPresent())
					continue;
				if (!w.includes(p))
					++w.droppedOutliers;
			}
		}
		r.push_back(std::move(w));
	}
	return r;
}

std::vector<ChildWorldLod> mergedChildren(const world::WorldModel& model, uint32_t worldId)
{
	std::vector<ChildWorldLod> r;
	for (auto& w : childWorldLod(model, worldId))
		if (w.merged)
			r.push_back(std::move(w));
	return r;
}

int lodLevelIndex(int level) { return level == 4 ? 0 : level == 8 ? 1 : level == 16 ? 2 : 3; }

float chunkScale(int level) { return static_cast<float>(level); }

std::array<float, 3> chunkCorner(int x, int y) { return {x * kCell, y * kCell, 0.0f}; }

uint32_t chunkSegmentCount(int level) { return level == 4 ? 16 : 1; }

std::string chunkFileName(std::string_view world, int level, int x, int y, std::string_view season)
{
	return season.empty() ? std::format("{}.{}.{}.{}.bto", world, level, x, y) : std::format("{}.{}.{}.{}.{}.bto", world, level, x, y, season);
}

std::optional<ChunkName> parseChunkFileName(std::string_view name)
{
	if (name.size() < 4 || !iequals(name.substr(name.size() - 4), ".bto"))
		return std::nullopt;
	name.remove_suffix(4);
	int v[3]{};
	for (int i = 2; i >= 0; --i) {
		const size_t dot = name.rfind('.');
		const char* end = name.data() + name.size();
		if (dot == std::string_view::npos)
			return std::nullopt;
		const auto [ptr, ec] = std::from_chars(name.data() + dot + 1, end, v[i]);
		if (ec != std::errc{} || ptr != end)  // the whole field: "0x" is not 0
			return std::nullopt;
		name = name.substr(0, dot);
	}
	if (name.empty())
		return std::nullopt;
	return ChunkName{std::string(name), v[0], v[1], v[2]};
}

std::vector<std::pair<ChunkName, std::filesystem::path>> objectChunkFiles(const std::filesystem::path& dir, std::string_view world)
{
	std::vector<std::pair<ChunkName, std::filesystem::path>> out;
	std::error_code ec;
	for (const auto& e : std::filesystem::directory_iterator(dir, ec))
		if (auto c = parseChunkFileName(pathU8(e.path().filename())); c && iequals(c->world, world))
			out.emplace_back(std::move(*c), e.path());
	return out;
}

std::vector<std::string> checkObjectLodChunk(const nif::ObjectLodInfo& info, const ChunkName& chunk)
{
	std::vector<std::string> problems;
	if (info.rootType != "NiNode" || info.rootName != "obj")
		problems.push_back(std::format("root {} '{}'", info.rootType, info.rootName));
	if (info.shapes.empty())
		problems.push_back("no shapes");
	const auto corner = chunkCorner(chunk.x, chunk.y);
	for (auto& s : info.shapes) {
		const std::string tag = std::format("shape '{}'", s.name);
		std::string_view stem = s.name;
		const bool large = stem.ends_with("-LargeRef");
		if (large)
			stem.remove_suffix(9);
		if (!std::ranges::contains(kObjectLodShapeNames, stem))
			problems.push_back(tag + " unknown name");
		if (large != s.largeRefData)
			problems.push_back(tag + (large ? " without DOLRED data" : " with DOLRED data"));
		if (s.type != "BSSubIndexTriShape" || s.parentType != "BSMultiBoundNode")
			problems.push_back(std::format("{} is {} under {}", tag, s.type, s.parentType));
		if (!s.vertices || !s.triangles)
			problems.push_back(tag + " empty");
		if (s.diffuse.empty())
			problems.push_back(tag + " no diffuse");
		if (s.scale != chunkScale(chunk.level) || s.translation[0] != corner[0] || s.translation[1] != corner[1])
			problems.push_back(std::format("{} scale {} at {},{} (chunk: {} at {},{})", tag, s.scale, s.translation[0], s.translation[1], chunkScale(chunk.level), corner[0], corner[1]));
		if (s.segments != chunkSegmentCount(chunk.level) || s.segmentTriangles != s.triangles || !s.segmentsInOrder)
			problems.push_back(std::format("{} segments {} covering {} of {} triangles{}", tag, s.segments, s.segmentTriangles, s.triangles, s.segmentsInOrder ? "" : ", out of order"));
	}
	return problems;
}

uint8_t chunkSegment(const ChunkRequest& req, const std::array<int, 2>& cell)
{
	if (chunkSegmentCount(req.level) == 1)
		return 0;
	return static_cast<uint8_t>(std::clamp(cell[0] - req.x, 0, 3) * 4 + std::clamp(cell[1] - req.y, 0, 3));
}

std::string RotationConvention::name() const
{
	return std::format("{}{}{}{}", sign < 0 ? '-' : '+', "XYZ"[order[0]], "XYZ"[order[1]], "XYZ"[order[2]]);
}

std::vector<RotationConvention> RotationConvention::all()
{
	std::vector<RotationConvention> r;
	std::array<int, 3> o{0, 1, 2};
	do
		for (float s : {-1.0f, 1.0f})
			r.push_back({o, s});
	while (std::next_permutation(o.begin(), o.end()));
	return r;
}

Mat3 rotationMatrix(const std::array<float, 3>& angles, const RotationConvention& rc)
{
	const auto& o = rc.order;
	return mul(mul(axis(o[0], rc.sign * angles[o[0]]), axis(o[1], rc.sign * angles[o[1]])), axis(o[2], rc.sign * angles[o[2]]));
}

void MeshCache::dropGroundBlend(std::vector<nif::Mesh>& meshes, const std::string& key, bool dressed)
{
	const size_t n = lod::dropGroundBlend(meshes);
	if (!n)
		return;
	std::lock_guard lock(mutex_);
	auto& c = groundBlend_[key];
	if (dressed)
		c.dressedMax = std::max(c.dressedMax, n);
	else
		c.file = n;
}

std::map<std::string, size_t> MeshCache::groundBlendModels() const
{
	std::lock_guard lock(mutex_);
	std::map<std::string, size_t> r;
	for (auto& [k, c] : groundBlend_)
		r[k] = c.file + c.dressedMax;
	return r;
}

namespace {
	// A model's cache key: lower case, under meshes\.
	std::string meshKey(const std::string& path)
	{
		std::string key = lower(path);
		if (!key.starts_with("meshes\\") && !key.starts_with("meshes/"))
			key = "meshes\\" + key;
		return key;
	}
}

const std::vector<nif::Mesh>* MeshCache::get(const std::string& path)
{
	const std::string key = meshKey(path);
	{
		std::lock_guard lock(mutex_);
		if (auto it = cache_.find(key); it != cache_.end())
			return it->second ? &*it->second : nullptr;
	}
	std::optional<std::vector<nif::Mesh>> meshes;  // parsed outside the lock; a racing thread's copy is dropped
	if (const auto generated = parseAutoLodPath(key)) {
		// Only the simplified copy is kept: full models are many and large.
		if (autoLod_)
			if (auto bytes = assets_.read(generated->second))
				if (auto full = nif::readMeshes(*bytes))
					if (auto s = simplifyModel(*full, generated->first, *autoLod_); !s.empty())
						meshes = std::move(s);
	}
	else if (auto bytes = assets_.read(key))
		meshes = nif::readMeshes(*bytes);
	if (meshes) {
		std::erase_if(*meshes, isRefractionShape);
		dropGroundBlend(*meshes, key, false);
	}
	std::lock_guard lock(mutex_);
	auto it = cache_.try_emplace(key, std::move(meshes)).first;
	return it->second ? &*it->second : nullptr;
}

const std::vector<nif::Mesh>* MeshCache::dressed(const std::string& path, const std::string& fullModel, std::span<const TextureSwap> swaps)
{
	const auto* raw = get(path);
	if (!raw || !materials_)
		return raw;
	Fnv swapList;
	for (auto& s : swaps)
		swapList.str(s.shape).str(s.diffuse).str(s.normal);
	const std::tuple<std::string, std::string, uint64_t> key{lower(path), lower(fullModel), swaps.empty() ? 0 : swapList.h};
	{
		std::lock_guard lock(mutex_);
		if (auto it = dressed_.find(key); it != dressed_.end())
			return &it->second;
	}
	auto d = materials_->dress(*raw, fullModel, swaps);  // outside the lock; a racing thread's copy is dropped
	dropGroundBlend(d, meshKey(path), true);
	std::lock_guard lock(mutex_);
	return &dressed_.try_emplace(key, std::move(d)).first->second;
}

MeshCache::Bounds MeshCache::bounds(const std::string& path)
{
	{
		std::lock_guard lock(mutex_);
		if (auto it = bounds_.find(lower(path)); it != bounds_.end())
			return it->second;
	}
	Bounds b;
	if (const auto* parts = get(path)) {
		std::array<float, 3> lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
		for (auto& m : *parts)
			for (auto& v : m.positions)
				for (int i = 0; i < 3; ++i) {
					lo[i] = std::min(lo[i], v[i]);
					hi[i] = std::max(hi[i], v[i]);
				}
		if (lo[0] <= hi[0])
			b = {lo, hi};
	}
	std::lock_guard lock(mutex_);
	return bounds_.try_emplace(lower(path), b).first->second;
}

float MeshCache::size(const std::string& path)
{
	const auto [lo, hi] = bounds(path);
	return std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) + (hi[2] - lo[2]) * (hi[2] - lo[2]));
}

std::pair<std::array<float, 3>, std::array<float, 3>> MeshCache::boundsOf(const std::string& path)
{
	const auto b = bounds(path);
	return {b.lo, b.hi};
}

float MeshCache::reach(const std::string& path)
{
	const auto [lo, hi] = bounds(path);
	float d = 0;
	for (int i = 0; i < 3; ++i) {
		const float e = std::max(std::abs(lo[i]), std::abs(hi[i]));
		d += e * e;
	}
	return std::sqrt(d);
}

MeshCache::DdsInfo MeshCache::ddsInfo(const std::string& path)
{
	if (path.empty() || path.starts_with(kLodliteTextures))
		return {};
	const std::string key = lower(path);
	{
		std::lock_guard lock(mutex_);
		if (auto it = ddsInfo_.find(key); it != ddsInfo_.end())
			return it->second;
	}
	DdsInfo info;
	if (const auto bytes = assets_.read(path)) {
		info.loadable = render::isSkyrimLoadableDds(*bytes);
		if (info.loadable)
			if (const auto sz = render::ddsSize(*bytes)) {
				info.width = (*sz)[0];
				info.height = (*sz)[1];
			}
	}
	std::lock_guard lock(mutex_);
	return ddsInfo_.try_emplace(key, info).first->second;
}

bool MeshCache::isLoadableTexture(const std::string& path)
{
	return ddsInfo(path).loadable;
}

bool MeshCache::needsTilingCap(const std::string& path, uint32_t maxSize)
{
	if (path.empty() || path.starts_with(kLodliteTextures))
		return false;
	const DdsInfo info = ddsInfo(path);
	return info.loadable && (info.width > maxSize || info.height > maxSize);
}

uint8_t ShapeTokens::of(std::string_view shapeName)
{
	const std::string n = lower(shapeName);
	auto has = [&](std::string_view t) { return n.find(t) != std::string::npos; };
	uint8_t t = 0;
	if (has("passthru")) t |= PassThru;
	if (has("noatlas")) t |= NoAtlas;
	if (has("usemipmaps")) t |= UseMipmaps;
	if (has("noreuv")) t |= NoReuv;
	if (has("fixednormals")) t |= FixedNormals;
	if (has("spherenormals")) t |= SphereNormals;
	return t;
}

uint8_t ShapeTokens::ofModel(std::string_view lodModelPath)
{
	const size_t slash = lodModelPath.find_last_of("\\/");
	return lower(lodModelPath.substr(slash == std::string_view::npos ? 0 : slash + 1)).find("passthru") != std::string::npos ? PassThru : 0;
}

std::array<float, 3> sphereNormalsCentre(const std::vector<nif::Mesh>& parts)
{
	std::array<float, 3> lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
	for (const auto& p : parts)
		for (const auto& v : p.positions)
			for (int c = 0; c < 3; ++c)
				lo[c] = std::min(lo[c], v[c]), hi[c] = std::max(hi[c], v[c]);
	return lo[0] <= hi[0] ? std::array<float, 3>{(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, lo[2]} : std::array<float, 3>{};
}

uint8_t modelShapeTokens(const std::string& lodModelPath, MeshCache& meshes)
{
	uint8_t t = ShapeTokens::ofModel(lodModelPath);
	if (const auto* parts = meshes.get(lodModelPath))
		for (const auto& m : *parts)
			t |= ShapeTokens::of(m.name);
	return t;
}

std::optional<float> modelTop(const std::string& meshPath, MeshCache& meshes)
{
	const auto* parts = meshes.get(meshPath);
	if (!parts)
		return std::nullopt;
	std::optional<float> top;
	for (const auto& m : *parts)
		for (const auto& v : m.positions)
			top = top ? std::max(*top, v[2]) : v[2];
	return top;
}

float TreeBrightness::of(std::string_view shapeName) const
{
	const std::string n = lower(shapeName);
	if (n.find("flattrunk") != std::string::npos)
		return flatTrunk;
	if (n.find("trunk") != std::string::npos)
		return trunk;
	if (n.find("crown") != std::string::npos)
		return crown;
	return 1.0f;
}

bool MeshCache::hasLowAlpha(const std::string& path)
{
	if (path.empty() || path.starts_with(kLodliteTextures))
		return false;
	const std::string key = lower(path);
	{
		std::lock_guard lock(mutex_);
		if (auto it = lowAlpha_.find(key); it != lowAlpha_.end())
			return it->second;
	}
	bool low = false;
	if (const auto bytes = assets_.read(path))
		low = render::ddsHasLowAlpha(*bytes);
	std::lock_guard lock(mutex_);
	return lowAlpha_.try_emplace(key, low).first->second;
}

std::string opaqueTilingSourceOf(std::string_view diffPath)
{
	constexpr std::string_view kPbrLodPrefix = "textures\\lodlite\\pbr\\";
	if (diffPath.empty())
		return {};
	if (diffPath.starts_with(kPbrLodPrefix))
		return "textures\\pbr\\" + std::string(diffPath.substr(kPbrLodPrefix.size()));
	if (diffPath.starts_with(kLodliteTextures))
		return {};  // TexGen, atlases, trees, flat_n already manage their own alpha
	return std::string(diffPath);
}

MeshCache::TextureHealth MeshCache::textureHealth(const std::string& path, const std::string& fullModel, std::span<const TextureSwap> swaps)
{
	Fnv swapList;
	for (auto& s : swaps)
		swapList.str(s.shape).str(s.diffuse).str(s.normal);
	const std::tuple<std::string, std::string, uint64_t> key{lower(path), lower(fullModel), swaps.empty() ? 0 : swapList.h};
	{
		std::lock_guard lock(mutex_);
		if (auto it = health_.find(key); it != health_.end())
			return it->second;
	}

	auto checkList = [&](const std::vector<nif::Mesh>& list) {
		TextureHealth h;
		constexpr std::string_view kPbrLodPrefix = "textures\\lodlite\\pbr\\";
		for (const auto& m : list) {
			const std::string diffPath = texturesPath(m.material.textures[0]);
			if (diffPath.empty())
				continue;
			bool ok = false;
			if (diffPath.starts_with(kPbrLodPrefix)) {
				const std::string src = "textures\\pbr\\" + diffPath.substr(kPbrLodPrefix.size());
				ok = assets_.stamp(src) != 0 && isLoadableTexture(src);
			} else if (diffPath.starts_with(kLodliteTextures)) {
				ok = true;
			} else {
				ok = assets_.stamp(diffPath) != 0 && isLoadableTexture(diffPath);
			}
			++(ok ? h.valid : h.missing);
		}
		return h;
	};

	TextureHealth result;
	if (const auto* raw = get(path)) {
		// Fast path: when no raw shape has a missing/unloadable diffuse and there are no MODS swaps,
		// dressing cannot turn a valid raw texture into a missing one (except when the full model
		// itself is missing a texture, which AutoLod cannot fix). Avoids parsing full NIFs on clean models.
		const TextureHealth rawHealth = checkList(*raw);
		if (swaps.empty() && rawHealth.missing == 0) {
			result = rawHealth;
		} else if (const auto* parts = dressed(path, fullModel, swaps)) {
			result = checkList(*parts);
		}
	}
	std::lock_guard lock(mutex_);
	return health_.try_emplace(key, result).first->second;
}

bool MeshCache::hasMissingDiffuse(const std::string& path, const std::string& fullModel, std::span<const TextureSwap> swaps)
{
	if (!get(path))
		return true;
	return textureHealth(path, fullModel, swaps).missing > 0;
}

std::optional<LodModelChoice> refLodModel(const world::BaseObject& base, float scale, int level, const LodModelIndex* lodModels,
	const vfs::AssetSource& assets, MeshCache& meshes, const AutoLodConfig* autoLod, std::span<const TextureSwap> swaps,
	bool tree3d, float tree3dMinHeight)
{
	const int li = lodLevelIndex(level);
	if (tree3d && lodModels && (base.kind == world::BaseKind::Tree || base.kind == world::BaseKind::Static)) {
		auto model = lodModels->findTree3d(base.model, assets);
		for (size_t i = 0; !model && i < base.earlierModels.size(); ++i)  // as chooseLodModel: not one made for a tree of another size
			if (auto e = lodModels->findTree3d(base.earlierModels[i], assets); e && lodModels->fitsEarlier(base.model, base.earlierModels[i], *e, assets))
				model = std::move(e);
		auto texturesThere = [&](const std::string& path) {
			const auto* parts = meshes.get(path);
			return parts && !parts->empty() && std::ranges::all_of(*parts, [&](const nif::Mesh& m) {
				const std::string& t = m.material.textures[0];
				return t.empty() || assets.stamp(texturesPath(t)) != 0;
			});
		};
		auto tallEnough = [&](const std::string& path) {
			if (tree3dMinHeight <= 0)
				return true;
			auto top = base.model.empty() ? std::nullopt : modelTop(meshesPath(base.model), meshes);
			if (!top)
				top = modelTop(path, meshes);
			return top && *top * scale >= tree3dMinHeight;
		};
		if (model && tallEnough(*model) && texturesThere(*model) && meshes.textureHealth(*model, base.model, swaps).missing == 0)
			return LodModelChoice{*model, "3D tree LOD"};
	}
	int effLi = li;
	auto candidates = chooseLodModelCandidates(base, li, lodModels, assets);
	// Level 32 (3D World Map / uLockedObjectMapLOD=32): most vanilla and modded STAT records stop
	// at MNAM[2] / _lod_2, so fall back to LOD 16 models (matching DynDOLOD Level32).
	if (candidates.empty() && li == 3) {
		effLi = 2;
		candidates = chooseLodModelCandidates(base, 2, lodModels, assets);
	}
	if (candidates.empty()) {
		// Only objects no mod gives any LOD model: a set that stops at a level was cut there on purpose.
		if (autoLod && autoLod->enabled && autoLodCandidate(base)) {
			for (int l = 0; l < 4; ++l)
				if (l != li && chooseLodModel(base, l, lodModels, assets))
					return std::nullopt;
			return LodModelChoice{autoLodPath(base.model, li), "generated", true, false};
		}
		return std::nullopt;
	}

	auto pickClean = [&](int targetLi, std::optional<LodModelChoice>* bestPartial, MeshCache::TextureHealth* bestPartialHealth) -> std::optional<LodModelChoice> {
		auto cands = targetLi == effLi ? candidates : chooseLodModelCandidates(base, targetLi, lodModels, assets);
		for (auto& cand : cands) {
			if (!meshes.get(cand.path))
				continue;
			const auto h = meshes.textureHealth(cand.path, base.model, swaps);
			if (h.missing == 0)
				return cand;
			if (bestPartial && bestPartialHealth) {
				const bool better = !*bestPartial || (h.valid > 0 && bestPartialHealth->valid == 0) ||
					((h.valid > 0) == (bestPartialHealth->valid > 0) && h.missing < bestPartialHealth->missing);
				if (better) {
					*bestPartial = cand;
					*bestPartialHealth = h;
				}
			}
		}
		return std::nullopt;
	};

	std::optional<LodModelChoice> bestPartial;
	MeshCache::TextureHealth bestPartialHealth;
	if (auto clean = pickClean(effLi, &bestPartial, &bestPartialHealth)) {
		if (li > 0 && li < 3 && meshes.size(clean->path) * scale >= kSkylineSize)
			if (auto finer = pickClean(li - 1, nullptr, nullptr))
				return finer;
		return clean;
	}
	if (!bestPartial) {
		// Every shipped LOD candidate (e.g. an optional FOMOD LOD mesh referenced by STAT MNAM)
		// is missing or unreadable on disk: fall back to AutoLod (or tree billboard impostor)
		// when the full model is present and usable, reporting MissingModel only if that fails too.
		if (base.kind == world::BaseKind::Tree && !base.model.empty())
			return std::nullopt;
		if (autoLod && autoLod->enabled && autoLodCandidate(base)) {
			const std::string autoPath = autoLodPath(base.model, li);
			if (meshes.get(autoPath))
				return LodModelChoice{autoPath, "generated (missing LOD model)", true, true};
		}
		return candidates.front();
	}

	// Every shipped _lod candidate at this level names at least one missing/unloadable diffuse
	// texture (e.g. TexGen-only textures like hppstonewall01mixlod.dds or dwemwayshrinelod.dds).
	if (base.kind == world::BaseKind::Tree && !base.model.empty())
		return std::nullopt;  // fall back to lodlite's baked tree billboard impostor
	if (autoLod && autoLod->enabled && autoLodCandidate(base)) {
		const std::string autoPath = autoLodPath(base.model, li);
		const auto autoHealth = meshes.textureHealth(autoPath, base.model, swaps);
		if (autoHealth.valid > 0 && autoHealth.missing < bestPartialHealth.missing)
			return LodModelChoice{autoPath, "generated (missing LOD texture)", true, true};
	}
	return bestPartial;
}

std::vector<ChunkRef> worldRefs(const world::Worldspace* world, const std::vector<ChildWorldLod>& merged)
{
	std::vector<ChunkRef> out;
	for (auto& [id, r] : world->refs)
		out.push_back({id, &r, world});
	for (auto& m : merged)
		for (auto& [id, r] : m.world->refs)
			if (m.includes(r))
				out.push_back({id, &r, m.world});
	std::ranges::sort(out, {}, &ChunkRef::id);
	return out;
}

namespace {
	constexpr float kTwinGridCell = 512.0f;

	uint64_t twinGridKey(int gx, int gy)
	{
		return (uint64_t{static_cast<uint32_t>(gx)} << 32) | static_cast<uint32_t>(gy);
	}

	std::pair<int, int> twinGridCell(const std::array<float, 3>& pos)
	{
		return {static_cast<int>(std::floor(pos[0] / kTwinGridCell)), static_cast<int>(std::floor(pos[1] / kTwinGridCell))};
	}

	float twinDist2(const std::array<float, 3>& a, const std::array<float, 3>& b)
	{
		const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
		return dx * dx + dy * dy + dz * dz;
	}
}

WorldBox worldBounds(const world::BaseObject& base, const world::Placement& placement)
{
	WorldBox out;
	if (!base.hasBounds)
		return out;
	const float s = placement.scale > 0.0f ? placement.scale : 1.0f;
	const float xs[2] = {base.bounds[0] * s, base.bounds[3] * s};
	const float ys[2] = {base.bounds[1] * s, base.bounds[4] * s};
	const float zs[2] = {base.bounds[2] * s, base.bounds[5] * s};
	const Mat3 rot = rotationMatrix(placement.rot, RotationConvention{});
	out.lo = {FLT_MAX, FLT_MAX, FLT_MAX};
	out.hi = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
	for (float x : xs)
		for (float y : ys)
			for (float z : zs) {
				const auto r = apply(rot, {x, y, z});
				for (int k = 0; k < 3; ++k) {
					const float w = placement.pos[k] + r[k];
					out.lo[k] = std::min(out.lo[k], w);
					out.hi[k] = std::max(out.hi[k], w);
				}
			}
	out.valid = true;
	return out;
}

float boxCoverage(const WorldBox& a, const WorldBox& b, float margin)
{
	if (!a.valid || !b.valid)
		return 0.0f;
	double volA = 1.0, volI = 1.0;
	for (int k = 0; k < 3; ++k) {
		const double ea = std::max(1.0, static_cast<double>(a.hi[k] - a.lo[k]));
		const double lo = std::max(static_cast<double>(a.lo[k]), static_cast<double>(b.lo[k]) - margin);
		const double hi = std::min(static_cast<double>(a.hi[k]), static_cast<double>(b.hi[k]) + margin);
		volA *= ea;
		volI *= std::max(0.0, hi - lo);
	}
	return static_cast<float>(volI / volA);
}

std::string twinModelStem(std::string_view path)
{
	std::string s(path);
	if (const size_t slash = s.find_last_of("\\/"); slash != std::string::npos)
		s = s.substr(slash + 1);
	if (const size_t dot = s.rfind('.'); dot != std::string::npos)
		s.resize(dot);
	return lower(s);
}

std::string normTwinStem(std::string_view stem)
{
	static constexpr std::string_view kSuffixes[] = {"_ext", "ext", "_int", "int", "inner", "outer", "city"};
	for (const std::string_view suf : kSuffixes)
		if (stem.size() > suf.size() + 3 && stem.ends_with(suf))
			return std::string(stem.substr(0, stem.size() - suf.size()));
	return std::string(stem);
}

float yawDiffDeg(float aRad, float bRad)
{
	constexpr float kRadToDeg = 57.29577951308232f;
	float d = std::fmod((aRad - bRad) * kRadToDeg, 360.0f);
	if (d > 180.0f) d -= 360.0f;
	if (d < -180.0f) d += 360.0f;
	return std::abs(d);
}

bool isTwinMarkerModel(std::string_view path)
{
	if (path.empty())
		return true;
	const std::string p = lower(path);
	if (p.starts_with("markers\\") || p.starts_with("markers/") || p.find("\\markers\\") != std::string::npos)
		return true;
	const std::string st = twinModelStem(p);
	return st.starts_with("marker") || st.find("collisionmarker") != std::string::npos;
}

bool isChildRoadModel(std::string_view path)
{
	if (path.empty())
		return false;
	const std::string p = vfs::normalizePath(path);
	return p.starts_with("landscape\\roads\\") || p.starts_with("meshes\\landscape\\roads\\") ||
		p.find("\\landscape\\roads\\") != std::string::npos;
}

bool isChildLodProxyModel(std::string_view path)
{
	if (path.empty())
		return false;
	const std::string p = vfs::normalizePath(path);
	if (p.starts_with("lod\\") || p.starts_with("meshes\\lod\\") || p.find("\\lod\\") != std::string::npos)
		return true;
	const std::string st = twinModelStem(path);
	if (st.ends_with("_lod"))
		return true;
	if (const size_t pos = st.rfind("_lod_"); pos != std::string::npos && pos + 5 < st.size() &&
		std::isdigit(static_cast<unsigned char>(st[pos + 5])))
		return true;
	if (st.size() > 3 && st.ends_with("lod")) {
		if (std::isdigit(static_cast<unsigned char>(st[st.size() - 4])))
			return true;
		std::string_view raw = path;
		if (const size_t dot = raw.rfind('.'); dot != std::string_view::npos)
			raw = raw.substr(0, dot);
		if (raw.size() >= 3 && raw.ends_with("LOD"))
			return true;
	}
	return false;
}

void ParentTwins::addParentRef(const world::Placement* r)
{
	if (strict_) {
		if (r->alwaysPresent())
			parentByModel_.emplace(modelOf(r), r);
		return;
	}
	auto bit = model_.bases.find(r->base);
	if (bit == model_.bases.end() || !objectLodCandidate(bit->second.kind) || isTwinMarkerModel(bit->second.model))
		return;
	const auto& base = bit->second;
	Entry e;
	e.pos = r->pos;
	e.rotZ = r->rot[2];
	e.stem = twinModelStem(base.model);
	e.normStem = normTwinStem(e.stem);
	e.box = worldBounds(base, *r);
	e.maxExtent = e.box.maxExtent();
	e.alwaysPresent = r->alwaysPresent();
	e.hasLod = base.hasLodModel();
	const auto [gx, gy] = twinGridCell(r->pos);
	grid_[twinGridKey(gx, gy)].push_back(std::move(e));
}

void ParentTwins::addParentReplacedRef(const world::ReplacedRef& rr)
{
	auto bit = model_.bases.find(rr.base);
	if (bit == model_.bases.end() || !objectLodCandidate(bit->second.kind) || isTwinMarkerModel(bit->second.model))
		return;
	Entry e;
	e.pos = rr.pos;
	e.stem = twinModelStem(bit->second.model);
	e.normStem = normTwinStem(e.stem);
	e.alwaysPresent = false;
	const auto [gx, gy] = twinGridCell(rr.pos);
	grid_[twinGridKey(gx, gy)].push_back(std::move(e));
}

ParentTwins::ParentTwins(const world::WorldModel& model, const world::Worldspace* parent, const std::vector<ChunkRef>& refs, bool strict) :
	model_(model), strict_(strict)
{
	for (auto& r : refs)
		if (r.world == parent)
			addParentRef(r.ref);
	if (!strict_ && parent)
		for (const auto& rr : parent->replacedRefs)
			addParentReplacedRef(rr);
}

ParentTwins::ParentTwins(const world::WorldModel& model, const world::Worldspace* parent) :
	model_(model), strict_(false)
{
	if (!parent)
		return;
	for (auto& [id, r] : parent->refs)
		addParentRef(&r);
	for (const auto& rr : parent->replacedRefs)
		addParentReplacedRef(rr);
}

std::string ParentTwins::modelOf(const world::Placement* p) const
{
	auto b = model_.bases.find(p->base);
	return b == model_.bases.end() ? std::string() : lower(b->second.model);
}

bool ParentTwins::contains(const world::Placement* p) const
{
	if (strict_) {
		auto [lo, hi] = parentByModel_.equal_range(modelOf(p));
		for (auto it = lo; it != hi; ++it)
			if (twinDist2(it->second->pos, p->pos) < 64.0f)
				return true;
		return false;
	}
	auto bit = model_.bases.find(p->base);
	if (bit == model_.bases.end() || isTwinMarkerModel(bit->second.model))
		return false;
	const auto& base = bit->second;
	const std::string st = twinModelStem(base.model);
	const std::string nst = normTwinStem(st);
	const WorldBox cbox = worldBounds(base, *p);
	const float cmax = cbox.maxExtent();
	const auto [gx, gy] = twinGridCell(p->pos);
	for (int dx = -1; dx <= 1; ++dx)
		for (int dy = -1; dy <= 1; ++dy) {
			const auto it = grid_.find(twinGridKey(gx + dx, gy + dy));
			if (it == grid_.end())
				continue;
			for (const auto& e : it->second) {
				const float d2 = twinDist2(e.pos, p->pos);
				if (d2 > 384.0f * 384.0f)
					continue;
				// 1. Exact same stem within 32 u of ANY parent ref (including disabled/deleted/switchable
				// and pre-override/pre-BOS replacedRefs): prevents road/outskirts mods that disable, sink,
				// move, or swap a vanilla Tamriel rock/wall/road from resurrecting the forgotten backdrop
				// twin from the city child worldspace.
				if (d2 <= 32.0f * 32.0f && e.stem == st)
					return true;
				if (!e.alwaysPresent)
					continue;
				// 2. Same or exterior/interior/city normalized stem, allowing nudges up to min(384, 25% extent)
				// when yaw matches and (for > 32 u) the 3D OBND boxes genuinely overlap by >= 50%.
				if (e.stem == st || e.normStem == nst) {
					const float lim = std::clamp(0.25f * std::max(cmax, e.maxExtent), 32.0f, 384.0f);
					if (d2 <= lim * lim && yawDiffDeg(p->rot[2], e.rotZ) <= 25.0f) {
						if (d2 <= 32.0f * 32.0f) {
							if (!cbox.valid || !e.box.valid || e.maxExtent >= 0.55f * cmax)
								return true;
						} else if (cbox.valid && e.box.valid && boxCoverage(cbox, e.box, 0.0f) >= 0.50f) {
							return true;
						}
					}
				}
				// 3. Different-stem same-origin twin (<= 16 u): symmetric 3D OBND coverage >= 70%
				// (e.g. WRWallMainGate01 vs WRWallMainGate01EXT, modded ClosedCities vs Exterior gatehouses,
				// SolitudeRockArch03Int vs SolitudeRockArch03), or one-way >= 70% inside a composite *lod* parent.
				if (d2 <= 16.0f * 16.0f && cbox.valid && e.box.valid) {
					const float covC = boxCoverage(cbox, e.box, 32.0f);
					if (covC >= 0.70f) {
						if (boxCoverage(e.box, cbox, 32.0f) >= 0.70f)
							return true;
						if (e.hasLod && e.stem.find("lod") != std::string::npos)
							return true;
					}
				}
			}
		}
	return false;
}

bool isRockClutter(const world::BaseObject& base)
{
	return lower(base.model).find("landscape\\rocks\\") != std::string::npos;
}

std::optional<RefOutcome> classifyRef(const ChunkRequest& req, const ChunkRef& cr, const ParentTwins& twins, MeshCache& meshes)
{
	using K = RefOutcome::Kind;
	const auto& [id, r, world] = cr;
	auto b = req.model->bases.find(r->base);
	if (b == req.model->bases.end() || !objectLodCandidate(b->second.kind))
		return std::nullopt;
	const auto& base = b->second;
	if (req.level >= 32 && base.kind == world::BaseKind::Tree)
		return std::nullopt;  // Level 32 (3D world map) is objects-only (matches DynDOLOD Level32)
	// Large refs of a merged child world (its RNAM) are large only inside that world: from
	// the parent they are never loaded as full models, so -LargeRef LOD (hidden near the
	// player in favour of the loaded model) would leave a hole. Only LOD4 carries per-cell
	// segments that the engine hides for large refs; LOD8/16 never hide -LargeRef shapes,
	// so splitting them there only doubles draw calls.
	const bool large = req.level == 4 && world == req.world && (req.largeRefs ? *req.largeRefs : req.world->largeRefs).contains(id);
	RefOutcome o{id, r, &base, world, K::Built, large};
	bool generated = false;
	bool brokenLodFallback = false;
	const auto swaps = textureSwaps(*req.model, base);
	if (auto c = refLodModel(base, r->scale, req.level, req.lodModels, *req.assets, meshes, req.autoLod, swaps, req.ultraTrees, req.tree3dMinHeight)) {
		o.model = std::move(c->path);
		o.source = c->source;
		generated = c->generated;
		brokenLodFallback = c->brokenLodFallback;
	}
	if (r->flags & esp::RecFlag::Deleted) o.kind = K::Deleted;
	else if (r->startsDisabled) o.kind = K::Disabled;
	else if (r->switchable) o.kind = K::Switchable;
	else if (world == req.world && r->isFullLod()) o.kind = K::FullLod;
	else if (req.dynamicRefs && req.dynamicRefs->contains(id)) o.kind = K::Dynamic;
	else if (world != req.world && (isChildRoadModel(base.model) || isChildLodProxyModel(base.model) || twins.contains(r))) o.kind = K::Duplicate;
	else if (o.model.empty() && base.kind == world::BaseKind::Tree && !base.model.empty()) o.kind = K::Tree;
	else if (o.model.empty()) o.kind = K::NoLodModel;
	else if (generated && (!meshes.get(o.model) || (!brokenLodFallback && meshes.size(o.model) * r->scale < req.autoLod->minSize[lodLevelIndex(req.level)]))) {
		o.kind = K::NoLodModel;  // nothing solid to simplify, over budget, or too small to show at this level
		o.model.clear();
	}
	else if (!meshes.get(o.model)) o.kind = K::MissingModel;
	else if (isRockClutter(base) && meshes.size(o.model) * r->scale < kMinClutterSize) o.kind = K::SmallClutter;
	return o;
}

namespace {
	// The refs of a request that lists none: every ref of the world and its merged children in the
	// chunk's cells, by FormID (deterministic output).
	std::vector<ChunkRef> collectChunkRefs(const ChunkRequest& req)
	{
		std::vector<ChunkRef> collected;
		auto collect = [&](const world::Worldspace* w, const ChildWorldLod* filter) {
			for (auto& [id, r] : w->refs) {
				if (filter && !filter->includes(r))
					continue;
				const auto c = r.cell();
				if (c[0] >= req.x && c[0] < req.x + req.level && c[1] >= req.y && c[1] < req.y + req.level)
					collected.push_back({id, &r, w});
			}
		};
		collect(req.world, nullptr);
		for (auto& m : req.merged)
			collect(m.world, &m);
		std::ranges::sort(collected, {}, &ChunkRef::id);
		return collected;
	}

	bool fitsOneShape(const nif::Mesh& m) { return m.positions.size() <= nif::kMaxShapeVertices && m.triangles.size() <= nif::kMaxShapeTriangles; }

	// The terms a part of a placed LOD model has (ShapeTokens): none for generated models.
	uint8_t partTokens(const RefOutcome& oc, const nif::Mesh& m)
	{
		if (std::string_view(oc.source) == "generated")
			return 0;
		return ShapeTokens::of(m.name) | ShapeTokens::ofModel(oc.model);
	}

	// atlasUvShift as the part's terms allow: none for noatlas / usemipmaps, and for noreuv unless
	// the UVs are in 0..1 already; none either for a passthru part with a slot 2 texture (that mask
	// is sampled with the same UVs, so it cannot move to the atlas without its diffuse).
	std::optional<std::array<float, 2>> partAtlasShift(const nif::Mesh& m, uint8_t tokens)
	{
		if (tokens & (ShapeTokens::NoAtlas | ShapeTokens::UseMipmaps))
			return std::nullopt;
		if ((tokens & ShapeTokens::PassThru) && !m.material.textures[2].empty())
			return std::nullopt;
		auto sh = atlasUvShift(m);
		if (sh && (tokens & ShapeTokens::NoReuv) && ((*sh)[0] != 0.0f || (*sh)[1] != 0.0f))
			return std::nullopt;
		return sh;
	}

	// The terrain that clips a ref's parts: the chunk's own world only (none: nothing is clipped).
	const world::Terrain* clipTerrain(const ChunkRequest& req, const ChunkRef& cr) { return cr.world == req.world ? req.terrain : nullptr; }

	std::vector<std::array<float, 3>> worldPositions(const nif::Mesh& m, const world::Placement& r, const Mat3& rot)
	{
		std::vector<std::array<float, 3>> wp(m.positions.size());
		for (size_t i = 0; i < wp.size(); ++i) {
			auto& v = m.positions[i];
			auto w = apply(rot, {v[0] * r.scale, v[1] * r.scale, v[2] * r.scale});
			wp[i] = {w[0] + r.pos[0], w[1] + r.pos[1], w[2] + r.pos[2]};
		}
		return wp;
	}

	// The triangles of a placed part that clipping keeps (all of them when 'clip' is null). The build
	// and the atlas planning both go through it: a part left with none gets no shape and no slot.
	std::vector<std::array<uint32_t, 3>> keptTriangles(const nif::Mesh& m, const std::vector<std::array<float, 3>>& wp, const world::Terrain* clip)
	{
		std::vector<std::array<uint32_t, 3>> tris;
		tris.reserve(m.triangles.size());
		for (auto& t : m.triangles)
			if (!clip || !buriedTriangle(*clip, wp[t[0]], wp[t[1]], wp[t[2]]))
				tris.push_back({t[0], t[1], t[2]});
		return tris;
	}
}

std::vector<nif::LodShape> buildObjectChunk(const ChunkRequest& req, MeshCache& meshes, ChunkStats* stats)
{
	ChunkStats st;

	std::vector<nif::LodShape> out;
	std::unordered_map<std::string, size_t> open;  // group key -> shape being filled

	const std::vector<ChunkRef> collected = req.refs ? std::vector<ChunkRef>{} : collectChunkRefs(req);
	const std::vector<ChunkRef>& refs = req.refs ? *req.refs : collected;

	std::optional<ParentTwins> localTwins;
	if (!req.twins)
		localTwins.emplace(*req.model, req.world, refs);
	const ParentTwins& twins = req.twins ? *req.twins : *localTwins;

	// Counts a texture a shape names that no mod or archive has (ChunkStats::missingTextures).
	auto checkTexture = [&](const std::string& t) {
		if (t.empty() || !req.assets)
			return;
		std::string p = texturesPath(t);
		if (!p.starts_with(kLodliteTextures) && !req.assets->stamp(p))  // (lodlite's own are written by this build)
			++st.missingTextures[std::move(p)];
	};

	using K = RefOutcome::Kind;
	for (auto& cr : refs) {
		auto oc = classifyRef(req, cr, twins, meshes);
		if (!oc)
			continue;
		const world::Placement* r = cr.ref;
		const bool large = oc->large;
		const uint8_t segment = chunkSegment(req, r->cell());
		if (oc->kind == K::Tree)
			st.trees.push_back({oc->base->model, r->pos, rotationMatrix(r->rot, req.rotation), r->scale, large, segment, st.outcomes.size()});
		if (oc->kind == K::MissingModel)
			++st.missingModels[lower(oc->model)];
		if (oc->kind != K::Built) {
			st.outcomes.push_back(std::move(*oc));
			continue;
		}
		const auto* parts = meshes.dressed(oc->model, oc->base->model, textureSwaps(*req.model, *oc->base));
		// Tree LOD models: crown / trunk brightness (TreeBrightness).
		const bool treeModel = req.treeBrightness.any() && (oc->base->kind == world::BaseKind::Tree || std::string_view(oc->source) == "3D tree LOD");
		const size_t outcomeIdx = st.outcomes.size();
		st.outcomes.push_back(std::move(*oc));
		++st.refs;
		st.largeRefs += large;
		const Mat3 rot = rotationMatrix(r->rot, req.rotation);

		const world::Terrain* clip = clipTerrain(req, cr);
		// spherenormals: normals from the model's centre (bounds centre, at its base), found once per ref.
		std::optional<std::array<float, 3>> sphereCentre;
		auto centreOf = [&] {
			if (!sphereCentre)
				sphereCentre = sphereNormalsCentre(*parts);
			return *sphereCentre;
		};
		for (auto& m : *parts) {
			if (!fitsOneShape(m))
				continue;
			const float brightness = treeModel ? req.treeBrightness.of(m.name) : 1.0f;
			const uint8_t tokens = partTokens(st.outcomes[outcomeIdx], m);
			const bool passthru = tokens & ShapeTokens::PassThru;
			const auto wp = worldPositions(m, *r, rot);
			const auto tris = keptTriangles(m, wp, clip);
			st.clippedTriangles += m.triangles.size() - tris.size();
			if (tris.empty())
				continue;
			// Vertices kept, in their order: all of them unless triangles were clipped.
			std::vector<uint32_t> used, remap(wp.size(), 0);
			{
				std::vector<char> keep(wp.size(), tris.size() == m.triangles.size());
				for (auto& t : tris)
					for (auto i : t)
						keep[i] = 1;
				for (uint32_t i = 0; i < wp.size(); ++i)
					if (keep[i]) {
						remap[i] = static_cast<uint32_t>(used.size());
						used.push_back(i);
					}
			}
			const bool pass = alphaTested(m.material);
			const Cover cover = pass || passthru || !req.covers ? Cover::None : req.covers->of(*st.outcomes[outcomeIdx].base);  // no passthru snow shape
			// A part inside one texture repeat draws from the atlas page that holds its texture.
			const AtlasSlot* placed = nullptr;
			std::array<float, 2> shift{};
			if (req.atlas)
				if (const auto sh = partAtlasShift(m, tokens); sh && (placed = req.atlas->find(atlasKey(m.material, pass))))
					shift = *sh;
			// Guard against missing/unloadable diffuse textures and failed generated PBR/TexGen
			// copies on non-atlased shapes so broken paths never produce purple LOD geometry or
			// CTDs; also clear missing/unloadable normals so they receive flat_n.dds.
			std::string rawDiffuse = m.material.textures[0];
			std::string rawNormal = m.material.textures[1];
			if (!placed) {
				std::string diffPath = texturesPath(rawDiffuse);
				if (diffPath.empty())
					continue;  // empty diffuse leaves BSLightingShaderMaterial::diffuseTexture null (CTD in BSUtilityShader depth pass)
				bool usedOpaqueTiling = false;
				if (!pass && req.opaqueTilingTextures) {
					const std::string opSrc = opaqueTilingSourceOf(diffPath);
					if (!opSrc.empty() && req.opaqueTilingTextures->contains(opSrc)) {
						rawDiffuse = opaqueTilingLodTexturePath(opSrc);
						usedOpaqueTiling = true;
					}
				}
				if (!usedOpaqueTiling) {
					if (diffPath.starts_with(kLodliteTextures) && req.generatedTextures && !req.generatedTextures->contains(diffPath)) {
						constexpr std::string_view kPbrPrefix = "textures\\lodlite\\pbr\\";
						constexpr std::string_view kTexGenPbrPrefix = "textures\\lodlite\\texgen\\pbr\\";
						constexpr std::string_view kTexGenPrefix = "textures\\lodlite\\texgen\\";
						std::string fallback;
						if (diffPath.starts_with(kPbrPrefix))
							fallback = "textures\\pbr\\" + diffPath.substr(kPbrPrefix.size());
						else if (diffPath.starts_with(kTexGenPbrPrefix))
							fallback = "textures\\" + diffPath.substr(kTexGenPbrPrefix.size());
						else if (diffPath.starts_with(kTexGenPrefix))
							fallback = "textures\\" + diffPath.substr(kTexGenPrefix.size());
						if (!fallback.empty() && req.assets && req.assets->stamp(fallback) && meshes.isLoadableTexture(fallback)) {
							rawDiffuse = fallback;
							diffPath = fallback;
							if (texturesPath(rawNormal).starts_with(kTexGenPrefix))
								rawNormal.clear();
						} else {
							++st.missingTextures[diffPath + " (generation failed)"];
							continue;
						}
					}
					if (!diffPath.starts_with(kLodliteTextures) && req.assets) {
						if (!req.assets->stamp(diffPath)) {
							++st.missingTextures[diffPath];
							continue;  // missing diffuse would draw neon purple in game
						}
						if (!meshes.isLoadableTexture(diffPath)) {
							++st.missingTextures[diffPath + " (unloadable DDS)"];
							continue;
						}
					}
					if (req.tilingTextures && req.tilingTextures->contains(diffPath))
						rawDiffuse = tilingLodTexturePath(diffPath);
				}
				const std::string normPath = texturesPath(rawNormal);
				if (!normPath.empty() && normPath.starts_with("textures\\lodlite\\texgen\\") && req.generatedTextures &&
					!req.generatedTextures->contains(diffPath)) {
					rawNormal.clear();
				} else if (!normPath.empty() && !normPath.starts_with(kLodliteTextures) && req.assets &&
					(!req.assets->stamp(normPath) || !meshes.isLoadableTexture(normPath))) {
					rawNormal.clear();
				} else if (req.tilingTextures && req.tilingTextures->contains(normPath)) {
					rawNormal = tilingLodTexturePath(normPath);
				}
			}
			// passthru: the part's own shader (ShapeTokens), so only parts with the same one share a shape.
			std::string glow = passthru ? m.material.textures[2] : std::string{};
			// Its mask goes to the game as it is, so it gets the check the diffuse and normal have above.
			if (const std::string glowPath = texturesPath(glow); !glowPath.empty() && !glowPath.starts_with(kLodliteTextures) && req.assets &&
				req.assets->stamp(glowPath) && !meshes.isLoadableTexture(glowPath)) {
				++st.missingTextures[glowPath + " (unloadable DDS)"];
				glow.clear();
			}
			const uint32_t flags1 = passthru ? (m.material.flags1 & ~kPassthruDrop1) | kPassFlags1 : pass ? kPassFlags1 : kObjFlags1;
			const uint32_t flags2 = passthru ? (m.material.flags2 & ~kPassthruDrop2 & (glow.empty() ? ~kGlowMap2 : ~0u)) | 0x1u : pass ? kPassFlags2 : kObjFlags2;
			const std::string shader = passthru ? std::format("|pt {:x} {:x} {} {} {}", flags1, flags2, lower(glow), m.material.softLighting, m.material.rimPower) : std::string{};
			const std::string key = (placed ? std::format("atlas {}|{}|{}|{}", placed->page, pass, large, static_cast<int>(cover))
											: std::format("{}|{}|{}|{}|{}", lower(rawDiffuse), lower(rawNormal), pass, large, static_cast<int>(cover))) +
				shader;
			auto slot = open.find(key);
			if (slot == open.end() || !nif::shapeHasRoom(out[slot->second], used.size(), tris.size())) {
				nif::LodShape s;
				s.name = pass ? "objpassthru" : coverShapeName(cover);
				s.diffuse = placed ? req.atlas->diffusePath(placed->page) : rawDiffuse;
				s.normal = placed ? req.atlas->normalPath(placed->page) : rawNormal;
				if (!placed) {
					checkTexture(s.diffuse);
					checkTexture(s.normal);
					if (s.normal.empty()) {  // (an atlas page has a normal for every slot)
						s.normal = kFlatNormalTexture;
						++st.flatNormalShapes;
					}
				}
				s.flags1 = flags1;
				s.flags2 = flags2;
				if (passthru) {
					s.glow = glow;
					checkTexture(s.glow);
					s.softLighting = m.material.softLighting;
					s.rimPower = m.material.rimPower;
				}
				s.largeRef = large;
				out.push_back(std::move(s));
				slot = open.insert_or_assign(key, out.size() - 1).first;
			}
			auto& s = out[slot->second];
			const uint32_t first = static_cast<uint32_t>(s.positions.size());
			st.outcomes[outcomeIdx].spans.push_back({static_cast<uint32_t>(slot->second), first, static_cast<uint32_t>(used.size())});
			if (placed)
				st.atlasSlots.insert(placed->id);
			const auto normals = m.normals.empty() ? faceNormals(m) : m.normals;
			const auto& uvScale = m.material.uvScale;
			const auto& uvOff = m.material.uvOffset;
			const bool sphere = tokens & ShapeTokens::SphereNormals, fixed = tokens & ShapeTokens::FixedNormals;
			const std::array<float, 3> centre = sphere ? centreOf() : std::array<float, 3>{};
			for (uint32_t i : used) {
				s.positions.push_back(wp[i]);
				std::array<float, 3> n = normals[i];
				if (sphere) {
					const std::array<float, 3> d{m.positions[i][0] - centre[0], m.positions[i][1] - centre[1], m.positions[i][2] - centre[2]};
					if (const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]); len > 1e-4f)
						n = {d[0] / len, d[1] / len, d[2] / len};
				}
				s.normals.push_back(fixed ? n : apply(rot, std::as_const(n)));  // (as_const: not std::apply)
				std::array<float, 2> uv{0, 0};
				if (!m.uvs.empty())
					uv = {m.uvs[i][0] * uvScale[0] + uvOff[0], m.uvs[i][1] * uvScale[1] + uvOff[1]};
				s.uvs.push_back(placed ? req.atlas->map(*placed, {uv[0] - shift[0], uv[1] - shift[1]}) : uv);
				auto color = m.colors.empty() ? std::array<float, 4>{1, 1, 1, 1} : m.colors[i];
				if (brightness != 1.0f)
					for (int c = 0; c < 3; ++c)
						color[c] = std::clamp(color[c] * brightness, 0.0f, 1.0f);
				s.colors.push_back(color);
			}
			for (auto& t : tris)
				s.triangles.push_back({remap[t[0]] + first, remap[t[1]] + first, remap[t[2]] + first});
			s.segments.insert(s.segments.end(), tris.size(), segment);
		}
	}
	for (auto& s : out) {
		st.vertices += s.positions.size();
		st.triangles += s.triangles.size();
	}
	st.shapes = out.size();
	if (stats)
		*stats = std::move(st);
	return out;
}


uint64_t opaqueTilingModelKey(const std::vector<nif::Mesh>& parts, bool atlasEnabled, const vfs::AssetSource& assets, MeshCache& meshes, std::string_view termsModel)
{
	Fnv h;
	bool any = false;
	for (const auto& m : parts) {
		if (!fitsOneShape(m) || alphaTested(m.material))
			continue;
		const uint8_t tokens = termsModel.empty() ? uint8_t{0} : static_cast<uint8_t>(ShapeTokens::of(m.name) | ShapeTokens::ofModel(termsModel));
		if (atlasEnabled && partAtlasShift(m, tokens))
			continue;
		const std::string opSrc = opaqueTilingSourceOf(texturesPath(m.material.textures[0]));
		if (!opSrc.empty() && assets.stamp(opSrc) && meshes.hasLowAlpha(opSrc)) {
			h.str(opSrc);
			any = true;
		}
	}
	return any ? h.h : 0;
}

ChunkPlan planChunk(const ChunkRequest& req, MeshCache& meshes, bool planAtlas)
{
	const std::vector<ChunkRef> collected = req.refs ? std::vector<ChunkRef>{} : collectChunkRefs(req);
	const std::vector<ChunkRef>& refs = req.refs ? *req.refs : collected;
	std::optional<ParentTwins> localTwins;
	if (!req.twins)
		localTwins.emplace(*req.model, req.world, refs);
	const ParentTwins& twins = req.twins ? *req.twins : *localTwins;
	ChunkPlan plan;
	auto& keys = plan.atlasKeys;
	for (auto& cr : refs) {
		const auto oc = classifyRef(req, cr, twins, meshes);
		if (!oc || oc->kind != RefOutcome::Kind::Built)
			continue;
		const auto* parts = meshes.dressed(oc->model, oc->base->model, textureSwaps(*req.model, *oc->base));
		if (!parts)
			continue;
		// Only the parts the build keeps: clipping drops a part whose triangles are all buried.
		const world::Terrain* clip = clipTerrain(req, cr);
		const Mat3 rot = rotationMatrix(cr.ref->rot, req.rotation);
		for (auto& m : *parts) {
			const std::string diffPath = texturesPath(m.material.textures[0]);
			if (diffPath.empty())
				continue;
			const std::string normPath = texturesPath(m.material.textures[1]);
			const bool pass = alphaTested(m.material);
			const bool fits = fitsOneShape(m);
			const uint8_t tokens = partTokens(*oc, m);
			const bool atlased = planAtlas && fits && partAtlasShift(m, tokens).has_value();  // as the build places it
			std::optional<bool> kept;
			auto hasKept = [&] {
				if (!kept)
					kept = !keptTriangles(m, worldPositions(m, *cr.ref, rot), clip).empty();
				return *kept;
			};
			bool opaqueRedirected = false;
			if (!atlased && fits && !pass && req.assets) {
				const std::string opSrc = opaqueTilingSourceOf(diffPath);
				if (!opSrc.empty() && req.assets->stamp(opSrc) && meshes.hasLowAlpha(opSrc) && hasKept()) {
					plan.opaqueTilingSources.insert(opSrc);
					plan.textures.insert(lower(opaqueTilingLodTexturePath(opSrc)));
					opaqueRedirected = true;
				}
			}
			// Every part, as dressing lists the PBR and TexGen textures to write for all of them.
			if (!opaqueRedirected && diffPath.starts_with(kLodliteTextures))
				plan.textures.insert(diffPath);
			if (normPath.starts_with(kLodliteTextures))
				plan.textures.insert(normPath);
			if (tokens & ShapeTokens::PassThru)  // the slot 2 mask it keeps
				if (const std::string glowPath = texturesPath(m.material.textures[2]); glowPath.starts_with(kLodliteTextures))
					plan.textures.insert(glowPath);
			if (!fits)
				continue;
			if (atlased) {
				AtlasKey key = atlasKey(m.material, pass);
				if (!keys.contains(key) && hasKept())
					keys.insert(std::move(key));
				continue;
			}
			// Non-atlased (tiling) part: cap > 512px textures into textures\lodlite\tiling\.
			if (!hasKept())
				continue;
			if (!opaqueRedirected && !diffPath.starts_with(kLodliteTextures) && req.assets && req.assets->stamp(diffPath) && meshes.needsTilingCap(diffPath)) {
				plan.tilingSources.insert(diffPath);
				plan.textures.insert(lower(tilingLodTexturePath(diffPath)));
			}
			if (!normPath.empty() && !normPath.starts_with(kLodliteTextures) && req.assets && req.assets->stamp(normPath) && meshes.needsTilingCap(normPath)) {
				plan.tilingSources.insert(normPath);
				plan.textures.insert(lower(tilingLodTexturePath(normPath)));
			}
		}
	}
	return plan;
}

const char* outcomeName(RefOutcome::Kind k)
{
	using K = RefOutcome::Kind;
	switch (k) {
	case K::Built: return "built";
	case K::NoLodModel: return "no LOD model for this level";
	case K::MissingModel: return "LOD model file not found";
	case K::Tree: return "tree (to tree LOD)";
	case K::Disabled: return "initially disabled";
	case K::Switchable: return "enable parent (state changes in game)";
	case K::FullLod: return "is full LOD (always drawn by engine)";
	case K::Dynamic: return "dynamic (animated or quest-switched)";
	case K::Deleted: return "deleted";
	case K::Duplicate: return "duplicate of a parent-world ref";
	case K::SmallClutter: return "small rock clutter (no LOD)";
	}
	return "?";
}

}
