#include "OcclusionFile.h"

#include "util/Files.h"
#include "util/Hash.h"
#include "util/Parallel.h"
#include "util/Time.h"
#include "vfs/AssetSource.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <vector>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {

	constexpr int kSamplesPerCell = 4;  // 4x4 sub-cells per cell (1024 units each, matches DynDOLOD Q2 grid)
	constexpr float kSubCellSize = world::Terrain::kCellSize / float(kSamplesPerCell);
	constexpr float kNoBlocker = -1.0e9f;
	constexpr float kEyeMargin = 512.0f;       // player standing + horse/roof/porch margin
	constexpr float kClearance = 384.0f;       // safety margin above min(LAND) for terrain LOD error
	constexpr float kMaxAboveGround = 12288.0f; // 3 cells above terrain/water: rejects stray sky/holding-room refs
	constexpr float kRadiusCells = 112.0f;     // beyond max engine LOD draw distance (~100 cells)
	constexpr uint64_t kSolverVersion = 3;

	struct SamplePoint {
		float x = 0, y = 0, h = -FLT_MAX;
	};

	bool readHeader(const fs::path& path, TvdtFileHeader& hdr, uint64_t& fileSize)
	{
		std::error_code ec;
		fileSize = fs::file_size(path, ec);
		if (ec || fileSize < sizeof(TvdtFileHeader))
			return false;
		std::ifstream in(path, std::ios::binary);
		if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)))
			return false;
		if (std::memcmp(hdr.magic, kTvdtFileMagic, sizeof(kTvdtFileMagic)) != 0 || hdr.version != kTvdtFileVersion)
			return false;
		if (hdr.width < 0 || hdr.height < 0 || hdr.bytesPerCell == 0 || hdr.nodeCount == 0)
			return false;
		const uint64_t indexBytes = uint64_t(hdr.width) * uint64_t(hdr.height) * sizeof(int32_t);
		const uint64_t bitsBytes = uint64_t(hdr.cellCount) * uint64_t(hdr.bytesPerCell);
		return fileSize == sizeof(TvdtFileHeader) + indexBytes + bitsBytes;
	}

	bool isIgnoredOcclusionModel(std::string_view model)
	{
		if (model.empty())
			return true;
		std::string p = vfs::normalizePath(model);
		if (p.starts_with("meshes\\"))
			p.erase(0, 7);
		const size_t slash = p.find_last_of('\\');
		const std::string_view name = slash == std::string::npos ? std::string_view(p) : std::string_view(p).substr(slash + 1);
		if (p.starts_with("markers\\") || p.starts_with("sky\\") || p.starts_with("effects\\") ||
			p.starts_with("magic\\") || p.starts_with("traps\\") || p.starts_with("water\\") ||
			p.find("\\sky\\") != std::string::npos || p.find("\\effects\\") != std::string::npos)
			return true;
		if (name.starts_with("marker") || name.starts_with("xmarker") || name.starts_with("fx") ||
			name.find("editormarker") != std::string_view::npos ||
			p.find("cloud") != std::string::npos || p.find("fxfog") != std::string::npos ||
			p.find("fogfx") != std::string::npos || p.find("fxmist") != std::string::npos)
			return true;
		return false;
	}

	bool isLandscapeTerrainMesh(std::string_view model)
	{
		std::string p = vfs::normalizePath(model);
		if (p.starts_with("meshes\\"))
			p.erase(0, 7);
		return p.find("landscape\\mountains\\") != std::string::npos ||
			p.find("landscape\\rocks\\") != std::string::npos ||
			p.find("landscape\\unique\\") != std::string::npos;
	}

	bool baseCountsForOcclusion(world::BaseKind kind, bool eyeOnly)
	{
		switch (kind) {
		case world::BaseKind::Static:
		case world::BaseKind::MovableStatic:
		case world::BaseKind::Tree:
			return true;
		case world::BaseKind::Door:
			return eyeOnly;
		default:
			return false;
		}
	}

	// Conservative rotated AABB of [lo, hi] scaled by 'scale', rotated by 'rot', translated by 'pos'.
	void transformedAabb(const std::array<float, 3>& lo, const std::array<float, 3>& hi, const std::array<float, 3>& pos,
		const std::array<float, 3>& rot, float scale, const RotationConvention& rc,
		std::array<float, 3>& outLo, std::array<float, 3>& outHi)
	{
		const Mat3 R = rotationMatrix(rot, rc);
		outLo = {FLT_MAX, FLT_MAX, FLT_MAX};
		outHi = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
		for (int c = 0; c < 8; ++c) {
			const float lx = ((c & 1) ? hi[0] : lo[0]) * scale;
			const float ly = ((c & 2) ? hi[1] : lo[1]) * scale;
			const float lz = ((c & 4) ? hi[2] : lo[2]) * scale;
			const float wx = R[0][0] * lx + R[0][1] * ly + R[0][2] * lz + pos[0];
			const float wy = R[1][0] * lx + R[1][1] * ly + R[1][2] * lz + pos[1];
			const float wz = R[2][0] * lx + R[2][1] * ly + R[2][2] * lz + pos[2];
			outLo[0] = std::min(outLo[0], wx);
			outLo[1] = std::min(outLo[1], wy);
			outLo[2] = std::min(outLo[2], wz);
			outHi[0] = std::max(outHi[0], wx);
			outHi[1] = std::max(outHi[1], wy);
			outHi[2] = std::max(outHi[2], wz);
		}
	}

	// True when the line of sight from eye e to target t passes no blocker standing more than
	// kClearance above it. Ray starts/ends at the facing edges of sub-cells e and t so standing
	// on a cliff lip or viewing the near edge of a distant chunk is always conservatively covered.
	bool rayVisible(const float* blocker, int gridW, const SamplePoint& e, const SamplePoint& t)
	{
		const float dx = t.x - e.x;
		const float dy = t.y - e.y;
		const int len = static_cast<int>(std::max(std::abs(dx), std::abs(dy)));
		if (len <= 2)
			return true;
		const float invLen = 1.0f / float(len);
		const float sx = dx * invLen;
		const float sy = dy * invLen;
		// Facing edges sit 0.5 sub-cells in from each endpoint; interior steps s = 2 .. len - 2
		// lie strictly between them (skipping immediate 1-subcell overhang/lip neighbors).
		const float span = float(len - 1);
		const float dh = (t.h - e.h) / span;
		for (int s = 2; s <= len - 2; ++s) {
			const int rx = static_cast<int>(e.x + sx * float(s) + 0.5f);
			const int ry = static_cast<int>(e.y + sy * float(s) + 0.5f);
			const float lineZ = e.h + dh * (float(s) - 0.5f);
			if (blocker[size_t(ry) * size_t(gridW) + size_t(rx)] > lineZ + kClearance)
				return false;
		}
		return true;
	}

}

std::string tvdtFilePath(std::string_view worldEditorId)
{
	return std::format("lodlite\\{}.tvdt", vfs::normalizePath(worldEditorId));
}

bool tvdtFileCurrent(const fs::path& out, std::string_view worldEditorId, const LodSettings& settings)
{
	const auto layout = TvdtLayout::of(settings);
	if (!layout)
		return true;
	TvdtFileHeader hdr{};
	uint64_t size = 0;
	if (!readHeader(pathBelow(out, tvdtFilePath(worldEditorId)), hdr, size))
		return false;
	return hdr.bytesPerCell == static_cast<uint32_t>(layout->byteCount()) &&
		hdr.nodeCount == static_cast<uint32_t>(layout->nodes());
}

size_t removeTvdtFile(const fs::path& out, std::string_view worldEditorId)
{
	std::error_code ec;
	return fs::remove(pathBelow(out, tvdtFilePath(worldEditorId)), ec) ? 1 : 0;
}

OcclusionFileStats writeWorldTvdt(const fs::path& out, const world::WorldModel& model, uint32_t worldId,
	const world::Terrain& terrain, const LodSettings& settings, const LodModelIndex* lodModels, const vfs::AssetSource& assets,
	MeshCache& meshes, const TreeImpostorCache* impostors, const RotationConvention& rotation, unsigned threads)
{
	const auto t0 = std::chrono::steady_clock::now();
	OcclusionFileStats stats;
	const auto wit = model.worlds.find(worldId);
	if (wit == model.worlds.end())
		return stats;
	const world::Worldspace& world = wit->second;
	const auto layoutOpt = TvdtLayout::of(settings);
	if (!layoutOpt) {
		removeTvdtFile(out, world.editorId);
		return stats;
	}
	const TvdtLayout& layout = *layoutOpt;
	const int stride = settings.stride;
	const int gridW = stride * kSamplesPerCell;
	const size_t gridCount = size_t(gridW) * size_t(gridW);
	const float defaultLand = terrain.defaultHeight().value_or(-14000.0f);

	// 1. Terrain + water height grids.
	std::vector<float> blocker(gridCount, kNoBlocker);
	std::vector<float> groundTop(gridCount, defaultLand);
	std::vector<float> target(gridCount, defaultLand);
	std::vector<float> eye(gridCount, defaultLand);
	std::vector<uint8_t> activeCell(size_t(stride) * size_t(stride), 0);

	constexpr int kVertsPerCell = world::Terrain::kGrid - 1;  // 32
	constexpr int kSubVerts = kVertsPerCell / kSamplesPerCell; // 16

	for (int cyOff = 0; cyOff < stride; ++cyOff) {
		const int cy = settings.swY + cyOff;
		for (int cxOff = 0; cxOff < stride; ++cxOff) {
			const int cx = settings.swX + cxOff;
			const auto water = terrain.cellWater(cx, cy);
			if (terrain.hasLand(cx, cy)) {
				activeCell[size_t(cyOff) * size_t(stride) + size_t(cxOff)] = 1;
				const auto hg = terrain.heightGrid(cx * kVertsPerCell, cy * kVertsPerCell, world::Terrain::kGrid);
				for (int j = 0; j < kSamplesPerCell; ++j) {
					for (int i = 0; i < kSamplesPerCell; ++i) {
						float lo = FLT_MAX;
						float hi = -FLT_MAX;
						const int vx0 = i * kSubVerts;
						const int vy0 = j * kSubVerts;
						for (int v = 0; v <= kSubVerts; ++v) {
							const float* row = &hg[size_t(vy0 + v) * size_t(world::Terrain::kGrid) + size_t(vx0)];
							for (int u = 0; u <= kSubVerts; ++u) {
								const float z = row[u];
								if (!std::isnan(z)) {
									lo = std::min(lo, z);
									hi = std::max(hi, z);
								}
							}
						}
						const size_t idx = size_t(cyOff * kSamplesPerCell + j) * size_t(gridW) + size_t(cxOff * kSamplesPerCell + i);
						if (lo <= hi) {
							blocker[idx] = lo;  // strictly min(LAND)
							const float surf = water ? std::max(hi, *water) : hi;
							groundTop[idx] = surf;
							target[idx] = surf;
							eye[idx] = surf;
						} else {
							const float surf = water ? std::max(defaultLand, *water) : defaultLand;
							groundTop[idx] = surf;
							target[idx] = surf;
							eye[idx] = surf;
						}
					}
				}
			} else {
				const float surf = water ? std::max(defaultLand, *water) : defaultLand;
				for (int j = 0; j < kSamplesPerCell; ++j) {
					for (int i = 0; i < kSamplesPerCell; ++i) {
						const size_t idx = size_t(cyOff * kSamplesPerCell + j) * size_t(gridW) + size_t(cxOff * kSamplesPerCell + i);
						groundTop[idx] = surf;
						target[idx] = surf;
						eye[idx] = surf;
					}
				}
			}
		}
	}

	// 2. Object, tree, and kUseLODData child-world tops (raise target and/or eye, NEVER blocker).
	// Cache base -> optional LOD4 bounds so each base is resolved at most once.
	struct BaseTopInfo {
		bool resolved = false;
		bool hasBounds = false;
		std::array<float, 3> lo{}, hi{};
		float treeTop = 0.0f;
	};
	std::unordered_map<uint32_t, BaseTopInfo> baseCache;
	baseCache.reserve(model.bases.size() / 4 + 64);

	auto resolveBase = [&](uint32_t baseId, const world::BaseObject& base) -> const BaseTopInfo& {
		auto& info = baseCache[baseId];
		if (info.resolved)
			return info;
		info.resolved = true;
		if (base.kind == world::BaseKind::Tree) {
			if (impostors && !base.model.empty()) {
				if (const TreeImpostor* imp = impostors->find(base.model); imp && !imp->views.empty())
					info.treeTop = std::max(0.0f, imp->views[0].rect.top);
			}
			return info;
		}
		if (auto choice = chooseLodModel(base, 0, lodModels, assets)) {
			const auto [lo, hi] = meshes.boundsOf(choice->path);
			if (lo[0] <= hi[0] && (hi[0] > lo[0] || hi[1] > lo[1] || hi[2] > lo[2])) {
				info.hasBounds = true;
				info.lo = lo;
				info.hi = hi;
			}
		}
		return info;
	};

	const float originX = float(settings.swX) * world::Terrain::kCellSize;
	const float originY = float(settings.swY) * world::Terrain::kCellSize;

	auto raiseSubCell = [&](int sx, int sy, float topZ, bool raiseTarget, bool raiseEye) {
		if (sx < 0 || sy < 0 || sx >= gridW || sy >= gridW)
			return;
		const size_t idx = size_t(sy) * size_t(gridW) + size_t(sx);
		if (topZ > groundTop[idx] + kMaxAboveGround)
			return;
		if (raiseTarget && topZ > target[idx])
			target[idx] = topZ;
		if (raiseEye && topZ > eye[idx])
			eye[idx] = topZ;
	};

	auto addWorldRefs = [&](const world::Worldspace& w, bool raiseTarget, bool markActive) {
		for (const auto& [id, r] : w.refs) {
			if (r.startsDisabled && !r.switchable)
				continue;
			const auto bit = model.bases.find(r.base);
			if (bit == model.bases.end())
				continue;
			const world::BaseObject& base = bit->second;
			if (!baseCountsForOcclusion(base.kind, !raiseTarget))
				continue;
			if (isIgnoredOcclusionModel(base.model))
				continue;
			const auto cell = r.cell();
			if (!settings.covers(cell))
				continue;
			const int cxOff = cell[0] - settings.swX;
			const int cyOff = cell[1] - settings.swY;
			if (markActive)
				activeCell[size_t(cyOff) * size_t(stride) + size_t(cxOff)] = 1;

			const BaseTopInfo& info = resolveBase(r.base, base);
			const float scale = std::clamp(r.scale, 0.01f, 32.0f);
			const bool isTree = base.kind == world::BaseKind::Tree;
			const bool isLandMesh = !isTree && isLandscapeTerrainMesh(base.model);
			if (info.hasBounds) {
				std::array<float, 3> wLo{}, wHi{};
				transformedAabb(info.lo, info.hi, r.pos, r.rot, scale, rotation, wLo, wHi);
				const float topZ = wHi[2];
				int sx0 = static_cast<int>(std::floor((wLo[0] - originX) / kSubCellSize));
				int sy0 = static_cast<int>(std::floor((wLo[1] - originY) / kSubCellSize));
				int sx1 = static_cast<int>(std::floor((wHi[0] - originX) / kSubCellSize));
				int sy1 = static_cast<int>(std::floor((wHi[1] - originY) / kSubCellSize));
				const int pivSx = static_cast<int>(std::floor((r.pos[0] - originX) / kSubCellSize));
				const int pivSy = static_cast<int>(std::floor((r.pos[1] - originY) / kSubCellSize));
				// Targets: spread solid LOD meshes across their footprint so tall peaks/towers
				// near block edges stay visible. Eyes: never spread mountain/cliff summits into
				// adjacent valley-floor sub-cells; only walkable architecture raises eyes.
				if (sx1 - sx0 > 4 * kSamplesPerCell || sy1 - sy0 > 4 * kSamplesPerCell) {
					raiseSubCell(pivSx, pivSy, topZ, raiseTarget, !isLandMesh);
				} else {
					const bool spreadEye = !isLandMesh && (sx1 - sx0 <= kSamplesPerCell && sy1 - sy0 <= kSamplesPerCell);
					for (int sy = sy0; sy <= sy1; ++sy)
						for (int sx = sx0; sx <= sx1; ++sx)
							raiseSubCell(sx, sy, topZ, raiseTarget, spreadEye);
					if (!isLandMesh && !spreadEye)
						raiseSubCell(pivSx, pivSy, topZ, false, true);
				}
			} else {
				const float topZ = isTree
					? r.pos[2] + (info.treeTop > 0.0f ? info.treeTop : 600.0f) * scale
					: r.pos[2] + 256.0f * std::min(scale, 4.0f);
				const int sx = static_cast<int>(std::floor((r.pos[0] - originX) / kSubCellSize));
				const int sy = static_cast<int>(std::floor((r.pos[1] - originY) / kSubCellSize));
				// Trees raise target only (players don't stand on tree crowns); walkable statics/doors raise eyes.
				raiseSubCell(sx, sy, topZ, raiseTarget && isTree, !isTree && !isLandMesh);
			}
		}
	};

	addWorldRefs(world, true, false);
	// Include all child worldspaces that share this world's LOD tree (cities like WhiterunWorld,
	// SolitudeWorld, WindhelmWorld, RiftenWorld, plus elevated copies like WhiterunDragonsreachWorld).
	const auto merged = mergedChildren(model, worldId);
	std::unordered_set<uint32_t> mergedIds;
	for (const auto& m : merged) {
		for (const auto& [cid, cw] : model.worlds)
			if (&cw == m.world)
				mergedIds.insert(cid);
	}
	for (const auto& [cid, cw] : model.worlds) {
		if (cw.parent == worldId && (cw.parentFlags & world::kParentUseLod) != 0)
			addWorldRefs(cw, mergedIds.contains(cid), true);
	}

	// Collect active observer cells and their tight bounding box.
	int minX = stride, minY = stride, maxX = -1, maxY = -1;
	std::vector<std::array<int, 2>> cells;
	for (int cyOff = 0; cyOff < stride; ++cyOff) {
		for (int cxOff = 0; cxOff < stride; ++cxOff) {
			if (!activeCell[size_t(cyOff) * size_t(stride) + size_t(cxOff)])
				continue;
			minX = std::min(minX, cxOff);
			minY = std::min(minY, cyOff);
			maxX = std::max(maxX, cxOff);
			maxY = std::max(maxY, cyOff);
			cells.push_back({cxOff, cyOff});
		}
	}
	stats.cells = cells.size();
	if (cells.empty()) {
		removeTvdtFile(out, world.editorId);
		stats.seconds = secondsSince(t0);
		return stats;
	}

	// 3. Input hash directly over the finalized height grids + active cells + settings.
	// If the existing .tvdt file already matches this exact hash, skip raycasting and writing.
	Fnv h;
	h.add(kSolverVersion).add(kTvdtFileVersion).add(kSamplesPerCell).add(kEyeMargin).add(kClearance);
	h.add(settings.swX).add(settings.swY).add(settings.stride);
	h.bytes(blocker.data(), blocker.size() * sizeof(float));
	h.bytes(target.data(), target.size() * sizeof(float));
	h.bytes(eye.data(), eye.size() * sizeof(float));
	h.bytes(activeCell.data(), activeCell.size());
	const uint64_t inputHash = h.h;

	const fs::path dst = pathBelow(out, tvdtFilePath(world.editorId));
	const size_t bytesPerCell = layout.byteCount();
	{
		TvdtFileHeader existing{};
		uint64_t existingSize = 0;
		if (readHeader(dst, existing, existingSize) &&
			existing.hash == inputHash &&
			existing.bytesPerCell == static_cast<uint32_t>(bytesPerCell) &&
			existing.nodeCount == static_cast<uint32_t>(layout.nodes()) &&
			existing.cellCount == static_cast<uint32_t>(cells.size())) {
			stats.unchanged = true;
			stats.seconds = secondsSince(t0);
			return stats;
		}
	}

	// 4. Precompute the 4 quadrant max target points per LOD4 block, and the ancestor bit indices.
	const int blockSide = layout.side(0);  // stride / 4
	const size_t blockCount = size_t(blockSide) * size_t(blockSide);
	constexpr int kBlockSub = 4 * kSamplesPerCell;  // 8 sub-cells per LOD4 block side
	constexpr int kQuadSub = kBlockSub / 2;         // 4 sub-cells per quadrant side

	std::vector<std::array<SamplePoint, 4>> blockTargets(blockCount);
	for (int by = 0; by < blockSide; ++by) {
		for (int bx = 0; bx < blockSide; ++bx) {
			auto& pts = blockTargets[size_t(by) * size_t(blockSide) + size_t(bx)];
			for (int qy = 0; qy < 2; ++qy) {
				for (int qx = 0; qx < 2; ++qx) {
					SamplePoint best{};
					const int sx0 = bx * kBlockSub + qx * kQuadSub;
					const int sy0 = by * kBlockSub + qy * kQuadSub;
					for (int dy = 0; dy < kQuadSub; ++dy) {
						const float* row = &target[size_t(sy0 + dy) * size_t(gridW) + size_t(sx0)];
						for (int dx = 0; dx < kQuadSub; ++dx) {
							if (row[dx] > best.h) {
								best.h = row[dx];
								best.x = float(sx0 + dx);
								best.y = float(sy0 + dy);
							}
						}
					}
					pts[size_t(qy * 2 + qx)] = best;
				}
			}
			std::ranges::sort(pts, [](const SamplePoint& a, const SamplePoint& b) { return a.h > b.h; });
		}
	}

	const int topLevel = layout.topLevel();
	const int levels = topLevel + 1;
	std::vector<uint32_t> blockBits(blockCount * size_t(levels));
	for (int by = 0; by < blockSide; ++by) {
		for (int bx = 0; bx < blockSide; ++bx) {
			uint32_t* dstBits = &blockBits[(size_t(by) * size_t(blockSide) + size_t(bx)) * size_t(levels)];
			for (int l = 0; l <= topLevel; ++l)
				dstBits[l] = static_cast<uint32_t>(layout.nodeBit(l, bx >> l, by >> l));
		}
	}

	// 5. Parallel raycast per observer cell.
	std::vector<uint8_t> allBits(cells.size() * bytesPerCell, 0);
	std::atomic<uint64_t> totalVisibleBlocks{0};

	parallelFor(cells.size(), threads, [&](size_t ci) {
		const int cxOff = cells[ci][0];
		const int cyOff = cells[ci][1];
		const int ownBx = cxOff >> 2;
		const int ownBy = cyOff >> 2;

		// Pick the highest eye point in each of the cell's 2x2 quadrants (4 eyes per cell).
		std::array<SamplePoint, 4> eyes{};
		constexpr int kEyeQuad = kSamplesPerCell / 2;
		for (int qy = 0; qy < 2; ++qy) {
			for (int qx = 0; qx < 2; ++qx) {
				SamplePoint best{};
				const int sx0 = cxOff * kSamplesPerCell + qx * kEyeQuad;
				const int sy0 = cyOff * kSamplesPerCell + qy * kEyeQuad;
				for (int dy = 0; dy < kEyeQuad; ++dy) {
					const float* row = &eye[size_t(sy0 + dy) * size_t(gridW) + size_t(sx0)];
					for (int dx = 0; dx < kEyeQuad; ++dx) {
						if (row[dx] > best.h) {
							best.h = row[dx];
							best.x = float(sx0 + dx);
							best.y = float(sy0 + dy);
						}
					}
				}
				best.h += kEyeMargin;
				eyes[size_t(qy * 2 + qx)] = best;
			}
		}
		std::ranges::sort(eyes, [](const SamplePoint& a, const SamplePoint& b) { return a.h > b.h; });

		uint8_t* outRow = &allBits[ci * bytesPerCell];
		uint64_t visBlocks = 0;
		const float* blockerPtr = blocker.data();
		const float cellCx = float(cxOff) + 0.5f;
		const float cellCy = float(cyOff) + 0.5f;
		constexpr float kRadiusSq = kRadiusCells * kRadiusCells;
		const int byMin = std::max(0, static_cast<int>(std::floor((cellCy - kRadiusCells - 2.0f) / 4.0f)));
		const int byMax = std::min(blockSide - 1, static_cast<int>(std::ceil((cellCy + kRadiusCells - 2.0f) / 4.0f)));
		const int bxMin = std::max(0, static_cast<int>(std::floor((cellCx - kRadiusCells - 2.0f) / 4.0f)));
		const int bxMax = std::min(blockSide - 1, static_cast<int>(std::ceil((cellCx + kRadiusCells - 2.0f) / 4.0f)));

		for (int by = byMin; by <= byMax; ++by) {
			const float dyc = float(by * 4 + 2) - cellCy;
			const float dycSq = dyc * dyc;
			for (int bx = bxMin; bx <= bxMax; ++bx) {
				const float dxc = float(bx * 4 + 2) - cellCx;
				if (dxc * dxc + dycSq > kRadiusSq)
					continue;
				const size_t bi = size_t(by) * size_t(blockSide) + size_t(bx);
				bool vis = (bx == ownBx && by == ownBy);
				if (!vis) {
					const auto& targets = blockTargets[bi];
					for (const SamplePoint& e : eyes) {
						for (const SamplePoint& t : targets) {
							if (rayVisible(blockerPtr, gridW, e, t)) {
								vis = true;
								break;
							}
						}
						if (vis)
							break;
					}
				}
				if (vis) {
					++visBlocks;
					const uint32_t* bits = &blockBits[bi * size_t(levels)];
					for (int l = 0; l <= topLevel; ++l) {
						const uint32_t b = bits[l];
						outRow[b >> 3] |= static_cast<uint8_t>(1u << (b & 7));
					}
				}
			}
		}
		totalVisibleBlocks.fetch_add(visBlocks, std::memory_order_relaxed);
	});

	// 6. Write compact binary file: header + flat index + raw TVDT bitsets.
	const int wCells = maxX - minX + 1;
	const int hCells = maxY - minY + 1;
	std::vector<int32_t> index(size_t(wCells) * size_t(hCells), -1);
	for (size_t ci = 0; ci < cells.size(); ++ci) {
		const int ix = cells[ci][0] - minX;
		const int iy = cells[ci][1] - minY;
		index[size_t(iy) * size_t(wCells) + size_t(ix)] = static_cast<int32_t>(ci);
	}

	TvdtFileHeader hdr{};
	std::memcpy(hdr.magic, kTvdtFileMagic, sizeof(kTvdtFileMagic));
	hdr.version = kTvdtFileVersion;
	hdr.bytesPerCell = static_cast<uint32_t>(bytesPerCell);
	hdr.nodeCount = static_cast<uint32_t>(layout.nodes());
	hdr.minX = settings.swX + minX;
	hdr.minY = settings.swY + minY;
	hdr.width = wCells;
	hdr.height = hCells;
	hdr.cellCount = static_cast<uint32_t>(cells.size());
	hdr.hash = inputHash;

	const size_t indexBytes = index.size() * sizeof(int32_t);
	std::vector<uint8_t> blob(sizeof(hdr) + indexBytes + allBits.size());
	std::memcpy(blob.data(), &hdr, sizeof(hdr));
	std::memcpy(blob.data() + sizeof(hdr), index.data(), indexBytes);
	std::memcpy(blob.data() + sizeof(hdr) + indexBytes, allBits.data(), allBits.size());
	replaceFile(dst, blob);

	stats.written = true;
	stats.avgVisiblePct = 100.0 * double(totalVisibleBlocks.load()) / (double(cells.size()) * double(blockCount));
	stats.seconds = secondsSince(t0);
	return stats;
}

}
