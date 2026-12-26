#include "TreeBillboards.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::lod {

namespace {
	std::array<float, 3> apply(const Mat3& m, const std::array<float, 3>& v)
	{
		return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2], m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
			m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
	}

	// Same tree, same value on every build: hashed from the rounded position.
	float treeBrightness(const TreeInstance& t, const BillboardStyle& style)
	{
		uint32_t h = 2166136261u;
		for (float f : t.pos)
			h = (h ^ static_cast<uint32_t>(static_cast<int32_t>(std::lround(f)))) * 16777619u;
		h ^= h >> 15, h *= 0x2C1B3C6Du, h ^= h >> 12;
		const float u = static_cast<float>(h >> 8) / 16777216.0f;  // 0..1
		return std::clamp(style.brightness + style.brightnessVariance * (2 * u - 1), 0.0f, 1.0f);
	}

	float percentile(std::vector<float>& vals, float p)
	{
		if (vals.empty())
			return 0.0f;
		const size_t idx = std::min(vals.size() - 1, static_cast<size_t>(std::floor(p * static_cast<float>(vals.size() - 1) + 0.5f)));
		std::nth_element(vals.begin(), vals.begin() + idx, vals.end());
		return vals[idx];
	}

	struct LocalVert {
		std::array<float, 3> pos;
		std::array<float, 2> uv;
		std::array<float, 3> nrm;
		float shade;
	};

	struct ModelMesh {
		std::vector<LocalVert> verts;
		std::vector<std::array<uint32_t, 3>> tris;
		size_t quads = 0;
	};

	void appendFlatSideView(ModelMesh& out, const render::BakedView& v, const AtlasRect& uv, const BillboardStyle& style)
	{
		const auto right = v.view.right();
		const auto& r = v.rect;
		auto corner = [&](float x, float y) -> std::array<float, 3> {
			return {right[0] * x + v.view.up[0] * y, right[1] * x + v.view.up[1] * y, right[2] * x + v.view.up[2] * y};
		};
		const std::array<std::array<float, 3>, 4> pts = {
			corner(r.left, r.bottom), corner(r.right, r.bottom), corner(r.right, r.top), corner(r.left, r.top)};
		const std::array<std::array<float, 2>, 4> uvs = {
			std::array<float, 2>{uv.u0, uv.v1}, {uv.u1, uv.v1}, {uv.u1, uv.v0}, {uv.u0, uv.v0}};

		for (int side = 0; side < 2; ++side) {
			const float sign = side == 0 ? -1.0f : 1.0f;
			const std::array<float, 3> nrm{sign * v.view.dir[0], sign * v.view.dir[1], sign * v.view.dir[2]};
			const uint32_t b = static_cast<uint32_t>(out.verts.size());
			for (int k = 0; k < 4; ++k) {
				const float shade = (k < 2) ? style.bottomShade : 1.0f;
				out.verts.push_back({pts[k], uvs[k], nrm, shade});
			}
			if (side == 0) {
				out.tris.push_back({b, b + 1, b + 2});
				out.tris.push_back({b + 2, b + 3, b});
			} else {
				out.tris.push_back({b, b + 2, b + 1});
				out.tris.push_back({b + 2, b, b + 3});
			}
			++out.quads;
		}
	}

	// LOD4 side view: 4x5 grid with empty corner cells pruned and interior vertices displaced
	// outward along +/-v.dir using the baked depth map. Keeping vertex normals flat (-/+v.dir)
	// makes nifly's CalcTangentSpace project dP/dU and dP/dV orthogonal to +/-v.dir, recovering
	// the exact flat camera TBN frame so baked 3D normal maps are never double-tilted.
	void appendReliefSideView(ModelMesh& out, const render::BakedView& v, const AtlasRect& uv, const BillboardStyle& style)
	{
		constexpr int kCols = 4;
		constexpr int kRows = 5;
		constexpr float kReliefScale = 0.60f;
		constexpr uint8_t kCellAlphaMin = 16;
		constexpr uint8_t kDepthAlphaMin = 128;

		const uint32_t w = v.color.width;
		const uint32_t h = v.color.height;
		if (w < 4 || h < 4 || v.depth.data.size() != size_t(w) * h) {
			appendFlatSideView(out, v, uv, style);
			return;
		}

		// 1. Mark active grid cells (with +/-2 px mipmap safety margin).
		bool active[kRows][kCols]{};
		int activeCount = 0;
		for (int cy = 0; cy < kRows; ++cy) {
			const int py0 = std::max(0, static_cast<int>(std::floor((kRows - 1 - cy) * static_cast<float>(h) / kRows)) - 2);
			const int py1 = std::min(static_cast<int>(h), static_cast<int>(std::ceil((kRows - cy) * static_cast<float>(h) / kRows)) + 2);
			for (int cx = 0; cx < kCols; ++cx) {
				const int px0 = std::max(0, static_cast<int>(std::floor(cx * static_cast<float>(w) / kCols)) - 2);
				const int px1 = std::min(static_cast<int>(w), static_cast<int>(std::ceil((cx + 1) * static_cast<float>(w) / kCols)) + 2);
				bool hit = false;
				for (int py = py0; py < py1 && !hit; ++py)
					for (int px = px0; px < px1; ++px)
						if (v.color.at(static_cast<uint32_t>(px), static_cast<uint32_t>(py))[3] >= kCellAlphaMin) {
							hit = true;
							break;
						}
				active[cy][cx] = hit;
				if (hit)
					++activeCount;
			}
		}
		if (activeCount == 0) {
			appendFlatSideView(out, v, uv, style);
			return;
		}

		const auto& r = v.rect;
		const float spanX = r.right - r.left;
		const float spanY = r.top - r.bottom;
		const float rx = 0.5f * static_cast<float>(w) / kCols;
		const float ry = 0.5f * static_cast<float>(h) / kRows;

		// 2. Covered horizontal half-span per vertex row caps protrusion on leaning/asymmetric trees.
		float rowHalfW[kRows + 1]{};
		for (int gy = 0; gy <= kRows; ++gy) {
			const float pyC = (1.0f - static_cast<float>(gy) / kRows) * static_cast<float>(h);
			const int pyLo = std::clamp(static_cast<int>(std::floor(pyC - ry)), 0, static_cast<int>(h) - 1);
			const int pyHi = std::clamp(static_cast<int>(std::ceil(pyC + ry)), 1, static_cast<int>(h));
			int minPx = static_cast<int>(w), maxPx = -1;
			for (int py = pyLo; py < pyHi; ++py)
				for (int px = 0; px < static_cast<int>(w); ++px)
					if (v.color.at(static_cast<uint32_t>(px), static_cast<uint32_t>(py))[3] >= kDepthAlphaMin) {
						minPx = std::min(minPx, px);
						maxPx = std::max(maxPx, px);
					}
			if (maxPx >= minPx)
				rowHalfW[gy] = 0.5f * (static_cast<float>(maxPx - minPx + 1) / static_cast<float>(w)) * spanX;
		}

		// 3. Depth protrusion at strictly interior vertices; outer silhouette vertices stay at d = 0
		//    so front and back relief shells zip shut with zero edge gap.
		float disp[kRows + 1][kCols + 1]{};
		std::vector<float> samples;
		samples.reserve(static_cast<size_t>((2 * rx + 2) * (2 * ry + 2)));
		for (int gy = 1; gy < kRows; ++gy) {
			const float pyC = (1.0f - static_cast<float>(gy) / kRows) * static_cast<float>(h);
			const int pyLo = std::clamp(static_cast<int>(std::floor(pyC - ry)), 0, static_cast<int>(h) - 1);
			const int pyHi = std::clamp(static_cast<int>(std::ceil(pyC + ry)), 1, static_cast<int>(h));
			for (int gx = 1; gx < kCols; ++gx) {
				if (!(active[gy - 1][gx - 1] && active[gy - 1][gx] && active[gy][gx - 1] && active[gy][gx]))
					continue;
				const float pxC = (static_cast<float>(gx) / kCols) * static_cast<float>(w);
				const int pxLo = std::clamp(static_cast<int>(std::floor(pxC - rx)), 0, static_cast<int>(w) - 1);
				const int pxHi = std::clamp(static_cast<int>(std::ceil(pxC + rx)), 1, static_cast<int>(w));
				samples.clear();
				for (int py = pyLo; py < pyHi; ++py)
					for (int px = pxLo; px < pxHi; ++px) {
						if (v.color.at(static_cast<uint32_t>(px), static_cast<uint32_t>(py))[3] < kDepthAlphaMin)
							continue;
						const float d = v.depth.data[static_cast<size_t>(py) * w + static_cast<size_t>(px)];
						if (d < r.zFar - 1e-3f)
							samples.push_back(-d);  // camera looks along +dir: -depth is protrusion toward front
					}
				if (!samples.empty()) {
					const float p75 = percentile(samples, 0.75f);
					disp[gy][gx] = std::clamp(p75, 0.0f, rowHalfW[gy]) * kReliefScale;
				}
			}
		}

		// 4. Emit front (-dir) and back (+dir) shells over active cells only.
		const auto right = v.view.right();
		bool usedVert[kRows + 1][kCols + 1]{};
		for (int cy = 0; cy < kRows; ++cy)
			for (int cx = 0; cx < kCols; ++cx)
				if (active[cy][cx]) {
					usedVert[cy][cx] = usedVert[cy][cx + 1] = true;
					usedVert[cy + 1][cx] = usedVert[cy + 1][cx + 1] = true;
				}

		for (int side = 0; side < 2; ++side) {
			const float sign = side == 0 ? -1.0f : 1.0f;
			const std::array<float, 3> nrm{sign * v.view.dir[0], sign * v.view.dir[1], sign * v.view.dir[2]};
			uint32_t vid[kRows + 1][kCols + 1]{};
			for (int gy = 0; gy <= kRows; ++gy) {
				const float tY = static_cast<float>(gy) / kRows;
				const float y = r.bottom + spanY * tY;
				const float vCoord = uv.v1 + (uv.v0 - uv.v1) * tY;
				const float shade = style.bottomShade + (1.0f - style.bottomShade) * tY;
				for (int gx = 0; gx <= kCols; ++gx) {
					if (!usedVert[gy][gx])
						continue;
					const float tX = static_cast<float>(gx) / kCols;
					const float x = r.left + spanX * tX;
					const float uCoord = uv.u0 + (uv.u1 - uv.u0) * tX;
					const float dz = sign * disp[gy][gx];
					const std::array<float, 3> pos{
						right[0] * x + v.view.up[0] * y + v.view.dir[0] * dz,
						right[1] * x + v.view.up[1] * y + v.view.dir[1] * dz,
						right[2] * x + v.view.up[2] * y + v.view.dir[2] * dz};
					vid[gy][gx] = static_cast<uint32_t>(out.verts.size());
					out.verts.push_back({pos, {uCoord, vCoord}, nrm, shade});
				}
			}
			for (int cy = 0; cy < kRows; ++cy) {
				for (int cx = 0; cx < kCols; ++cx) {
					if (!active[cy][cx])
						continue;
					const uint32_t bl = vid[cy][cx];
					const uint32_t br = vid[cy][cx + 1];
					const uint32_t tr = vid[cy + 1][cx + 1];
					const uint32_t tl = vid[cy + 1][cx];
					// Symmetric radial diagonal orientation toward the crown center.
					const bool diagBlTr = (cx < kCols / 2) == (cy < kRows / 2);
					if (side == 0) {
						if (diagBlTr) {
							out.tris.push_back({bl, br, tr});
							out.tris.push_back({tr, tl, bl});
						} else {
							out.tris.push_back({bl, br, tl});
							out.tris.push_back({br, tr, tl});
						}
					} else {
						if (diagBlTr) {
							out.tris.push_back({bl, tr, br});
							out.tris.push_back({tr, bl, tl});
						} else {
							out.tris.push_back({bl, tl, br});
							out.tris.push_back({br, tl, tr});
						}
					}
					++out.quads;
				}
			}
		}
	}

	// LOD4 pitched conical crown cap built from the top-down view's depth field: 1 center apex +
	// 8 rim vertices (8 single-sided CCW upward-facing triangles). Eliminates hollow top-down '*'
	// gaps from elevated viewpoints while avoiding flat pancake slices or vertical texture stretch.
	void appendPitchedCrownCap(ModelMesh& out, const render::BakedView& v, const AtlasRect& uv, const render::ViewRect& sideRect,
		const BillboardStyle& style)
	{
		constexpr uint8_t kAlphaMin = 128;
		const uint32_t w = v.color.width;
		const uint32_t h = v.color.height;
		if (w < 4 || h < 4 || v.depth.data.size() != size_t(w) * h)
			return;

		const auto& r = v.rect;
		const float spanX = r.right - r.left;
		const float spanY = r.top - r.bottom;
		if (spanX <= 1e-3f || spanY <= 1e-3f)
			return;

		struct Sample {
			float x, y, z;
		};
		std::vector<Sample> samples;
		samples.reserve(size_t(w) * h / 2);
		int minPx = static_cast<int>(w), maxPx = -1, minPy = static_cast<int>(h), maxPy = -1;
		float covX0 = 1e30f, covX1 = -1e30f, covY0 = 1e30f, covY1 = -1e30f;
		double sumX = 0, sumY = 0;

		for (uint32_t py = 0; py < h; ++py) {
			const float y = r.top - spanY * ((static_cast<float>(py) + 0.5f) / static_cast<float>(h));
			for (uint32_t px = 0; px < w; ++px) {
				if (v.color.at(px, py)[3] < kAlphaMin)
					continue;
				const float d = v.depth.data[size_t(py) * w + px];
				if (d >= r.zFar - 1e-3f)
					continue;
				const float x = r.left + spanX * ((static_cast<float>(px) + 0.5f) / static_cast<float>(w));
				const float z = -d;  // top camera looks along -Z: depth = -z
				samples.push_back({x, y, z});
				minPx = std::min(minPx, static_cast<int>(px));
				maxPx = std::max(maxPx, static_cast<int>(px));
				minPy = std::min(minPy, static_cast<int>(py));
				maxPy = std::max(maxPy, static_cast<int>(py));
				covX0 = std::min(covX0, x), covX1 = std::max(covX1, x);
				covY0 = std::min(covY0, y), covY1 = std::max(covY1, y);
				sumX += x;
				sumY += y;
			}
		}
		if (samples.size() < 8 || maxPx < minPx || maxPy < minPy)
			return;

		const float crownR = 0.5f * std::max(covX1 - covX0, covY1 - covY0);
		if (crownR < 1.0f)
			return;

		// Tight covered rectangle padded by 2 px for mipmap safety, clamped to view rect.
		const float x0 = std::max(r.left, r.left + spanX * (static_cast<float>(std::max(0, minPx - 2)) / static_cast<float>(w)));
		const float x1 = std::min(r.right, r.left + spanX * (static_cast<float>(std::min(static_cast<int>(w), maxPx + 3)) / static_cast<float>(w)));
		const float y0 = std::max(r.bottom, r.top - spanY * (static_cast<float>(std::min(static_cast<int>(h), maxPy + 3)) / static_cast<float>(h)));
		const float y1 = std::min(r.top, r.top - spanY * (static_cast<float>(std::max(0, minPy - 2)) / static_cast<float>(h)));
		if (x1 - x0 < 1.0f || y1 - y0 < 1.0f)
			return;

		const float cx = std::clamp(static_cast<float>(sumX / samples.size()), x0 + 0.20f * (x1 - x0), x1 - 0.20f * (x1 - x0));
		const float cy = std::clamp(static_cast<float>(sumY / samples.size()), y0 + 0.20f * (y1 - y0), y1 - 0.20f * (y1 - y0));

		// 8 rim vertices ordered CCW around (cx, cy) viewed from +Z.
		const std::array<std::array<float, 2>, 8> rimXY = {{
			{x0, y0}, {cx, y0}, {x1, y0}, {x1, cy},
			{x1, y1}, {cx, y1}, {x0, y1}, {x0, cy},
		}};
		std::array<std::array<float, 2>, 8> rimDir{};
		for (size_t k = 0; k < 8; ++k) {
			const float dx = rimXY[k][0] - cx, dy = rimXY[k][1] - cy;
			const float len = std::max(std::hypot(dx, dy), 1e-6f);
			rimDir[k] = {dx / len, dy / len};
		}

		std::vector<float> allZ, coreZ;
		allZ.reserve(samples.size());
		std::array<std::vector<float>, 8> sectorZ;
		const float coreR2 = (0.35f * crownR) * (0.35f * crownR);
		const float outerR2 = (0.45f * crownR) * (0.45f * crownR);
		for (const auto& sp : samples) {
			allZ.push_back(sp.z);
			const float dx = sp.x - cx, dy = sp.y - cy;
			const float d2 = dx * dx + dy * dy;
			if (d2 <= coreR2)
				coreZ.push_back(sp.z);
			if (d2 >= outerR2) {
				const float invLen = 1.0f / std::sqrt(d2);
				const float ux = dx * invLen, uy = dy * invLen;
				size_t bestK = 0;
				float bestDot = -2.0f;
				for (size_t k = 0; k < 8; ++k) {
					const float dp = ux * rimDir[k][0] + uy * rimDir[k][1];
					if (dp > bestDot) {
						bestDot = dp;
						bestK = k;
					}
				}
				sectorZ[bestK].push_back(sp.z);
			}
		}

		const float z20 = percentile(allZ, 0.20f);
		const float z25 = percentile(allZ, 0.25f);
		const float z50 = percentile(allZ, 0.50f);
		const float z85 = percentile(allZ, 0.85f);
		const float zCore = coreZ.empty() ? z85 : percentile(coreZ, 0.75f);

		std::array<float, 8> zRim{};
		float zRimSum = 0.0f;
		for (size_t k = 0; k < 8; ++k) {
			const float zSec = sectorZ[k].size() >= 4 ? percentile(sectorZ[k], 0.35f) : z25;
			zRim[k] = std::clamp(0.5f * (zSec + z25), z20, z50);
			zRimSum += zRim[k];
		}
		const float zRimAvg = zRimSum / 8.0f;
		const float zHi = std::min(zCore, z85);
		const float zApex = std::max(zRimAvg, std::min(z85, std::clamp(zHi, zRimAvg + 0.15f * crownR, zRimAvg + 0.85f * crownR)));

		const auto right = v.view.right();
		const std::array<float, 3> upNrm{-v.view.dir[0], -v.view.dir[1], -v.view.dir[2]};
		const float sideSpan = std::max(sideRect.top - sideRect.bottom, 1.0f);
		auto emitVert = [&](float x, float y, float z) {
			const float uCoord = uv.u0 + (uv.u1 - uv.u0) * ((x - r.left) / spanX);
			const float vCoord = uv.v1 + (uv.v0 - uv.v1) * ((y - r.bottom) / spanY);
			const float tH = std::clamp((z - sideRect.bottom) / sideSpan, 0.0f, 1.0f);
			const float shade = style.bottomShade + (1.0f - style.bottomShade) * tH;
			const std::array<float, 3> pos{
				right[0] * x + v.view.up[0] * y - v.view.dir[0] * z,
				right[1] * x + v.view.up[1] * y - v.view.dir[1] * z,
				right[2] * x + v.view.up[2] * y - v.view.dir[2] * z};
			out.verts.push_back({pos, {uCoord, vCoord}, upNrm, shade});
		};

		const uint32_t centerIdx = static_cast<uint32_t>(out.verts.size());
		emitVert(cx, cy, zApex);
		for (size_t k = 0; k < 8; ++k)
			emitVert(rimXY[k][0], rimXY[k][1], zRim[k]);
		for (uint32_t k = 0; k < 8; ++k)
			out.tris.push_back({centerIdx, centerIdx + 1 + k, centerIdx + 1 + ((k + 1) % 8)});
		out.quads += 4;  // 8 triangles = 4 quad-equivalents for stats reporting
	}

	ModelMesh buildModelMesh(const TreeImpostor& imp, const TreeAtlas& atlas, const BillboardStyle& style, BillboardDetail detail)
	{
		ModelMesh mesh;
		const render::ViewRect& sideRect = imp.views[0].rect;
		for (size_t vi = 0; vi < imp.views.size(); ++vi) {
			const auto& v = imp.views[vi];
			const AtlasRect* uv = atlas.rect(imp, vi);
			if (!uv)
				continue;
			const bool top = v.view.dir[2] < -0.5f;
			if (top) {
				if (detail == BillboardDetail::Relief)
					appendPitchedCrownCap(mesh, v, *uv, sideRect, style);
				continue;
			}
			if (detail == BillboardDetail::Relief)
				appendReliefSideView(mesh, v, *uv, style);
			else
				appendFlatSideView(mesh, v, *uv, style);
		}
		return mesh;
	}
}

bool wantsBillboard(const TreeImpostor& tree, float scale, const TreeLodRules& rules)
{
	return !tree.views.empty() && tree.views[0].rect.top * scale >= rules.minHeight;
}

std::vector<const TreeImpostor*> billboardSet(const std::vector<TreeInstance>& trees, TreeImpostorCache& cache, const TreeLodRules& rules)
{
	std::vector<const TreeImpostor*> out;
	std::unordered_set<const TreeImpostor*> seen;
	for (auto& t : trees)
		if (auto* imp = cache.get(t.model); imp && wantsBillboard(*imp, t.scale, rules) && seen.insert(imp).second)
			out.push_back(imp);
	return out;
}

BillboardStats appendBillboards(std::vector<nif::LodShape>& shapes, const std::vector<TreeInstance>& trees, const TreeImpostorCache& cache,
	const TreeAtlas& atlas, const BillboardStyle& style, const TreeLodRules& rules, BillboardDetail detail)
{
	BillboardStats st;
	std::unordered_map<uint64_t, size_t> open;  // (page << 1) | large
	std::unordered_map<const TreeImpostor*, ModelMesh> templates;

	for (auto& t : trees) {
		const TreeImpostor* imp = cache.find(t.model);
		if (imp && !wantsBillboard(*imp, t.scale, rules)) {
			++st.small;
			continue;
		}
		const auto pageOpt = imp ? atlas.page(*imp) : std::nullopt;
		if (!imp || !pageOpt || !atlas.rect(*imp, 0)) {
			++st.skipped;
			continue;
		}
		const uint32_t page = *pageOpt;
		auto it = templates.find(imp);
		if (it == templates.end())
			it = templates.emplace(imp, buildModelMesh(*imp, atlas, style, detail)).first;
		const ModelMesh& tmpl = it->second;
		if (tmpl.verts.empty() || tmpl.tris.empty()) {
			++st.skipped;
			continue;
		}
		++st.trees;

		const uint64_t bucketKey = (uint64_t{page} << 1) | (t.large ? 1u : 0u);
		auto [openIt, inserted] = open.emplace(bucketKey, SIZE_MAX);
		size_t& slot = openIt->second;
		if (slot == SIZE_MAX || !nif::shapeHasRoom(shapes[slot], tmpl.verts.size(), tmpl.tris.size())) {
			const std::string pageDiffuse = treeAtlasPagePath(style.diffuse, page, false);
			const std::string pageNormal = treeAtlasPagePath(style.diffuse, page, true);
			nif::LodShape s;
			s.name = "treepassthru";
			s.diffuse = pageDiffuse;
			s.normal = pageNormal;
			s.glow = pageDiffuse;  // soft light mask: the atlas itself
			s.softLighting = style.softLighting;
			s.rimPower = style.rimPower;
			s.clampMode = 0;         // CLAMP_S_CLAMP_T: no atlas edge wrap bleeding
			s.noSpecular = true;
			s.flags1 = style.flags1;
			s.flags2 = style.flags2;
			s.largeRef = t.large;
			shapes.push_back(std::move(s));
			slot = shapes.size() - 1;
		}
		auto& s = shapes[slot];
		const float grey = treeBrightness(t, style);
		const uint32_t base = static_cast<uint32_t>(s.positions.size());
		s.positions.reserve(s.positions.size() + tmpl.verts.size());
		s.uvs.reserve(s.uvs.size() + tmpl.verts.size());
		s.normals.reserve(s.normals.size() + tmpl.verts.size());
		s.colors.reserve(s.colors.size() + tmpl.verts.size());
		for (const auto& lv : tmpl.verts) {
			const auto p = apply(t.rot, {lv.pos[0] * t.scale, lv.pos[1] * t.scale, lv.pos[2] * t.scale});
			const auto n = apply(t.rot, lv.nrm);
			const float vc = grey * lv.shade;
			s.positions.push_back({p[0] + t.pos[0], p[1] + t.pos[1], p[2] + t.pos[2]});
			s.uvs.push_back(lv.uv);
			s.normals.push_back(n);
			s.colors.push_back({vc, vc, vc, 1.0f});
		}
		s.triangles.reserve(s.triangles.size() + tmpl.tris.size());
		for (const auto& tri : tmpl.tris)
			s.triangles.push_back({base + tri[0], base + tri[1], base + tri[2]});
		s.segments.insert(s.segments.end(), tmpl.tris.size(), t.segment);
		st.quads += tmpl.quads;
		st.triangles += tmpl.tris.size();
	}
	return st;
}

}
