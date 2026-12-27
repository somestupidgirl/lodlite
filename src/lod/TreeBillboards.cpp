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

	void appendCard(ModelMesh& out, const TreeCard& card, const AtlasRect& uv, const TreeImpostor& tree, const BillboardStyle& style)
	{
		const auto& v = card.image.view;
		const auto& r = card.image.rect;
		const auto right = v.right();
		auto corner = [&](float x, float y) -> std::array<float, 3> {
			return {right[0] * x + v.up[0] * y + v.dir[0] * card.offset, right[1] * x + v.up[1] * y + v.dir[1] * card.offset,
				right[2] * x + v.up[2] * y + v.dir[2] * card.offset};
		};
		const std::array<std::array<float, 3>, 4> pts = {
			corner(r.left, r.bottom), corner(r.right, r.bottom), corner(r.right, r.top), corner(r.left, r.top)};
		const std::array<std::array<float, 2>, 4> uvs = {
			std::array<float, 2>{uv.u0, uv.v1}, {uv.u1, uv.v1}, {uv.u1, uv.v0}, {uv.u0, uv.v0}};
		const float height = std::max(tree.top - tree.bottom, 1.0f);

		for (int side = 0; side < 2; ++side) {
			const float sign = side == 0 ? -1.0f : 1.0f;
			const std::array<float, 3> nrm{sign * v.dir[0], sign * v.dir[1], sign * v.dir[2]};
			const uint32_t b = static_cast<uint32_t>(out.verts.size());
			for (int k = 0; k < 4; ++k) {
				const float up = std::clamp((pts[k][2] - tree.bottom) / height, 0.0f, 1.0f);
				out.verts.push_back({pts[k], uvs[k], nrm, style.bottomShade + (1.0f - style.bottomShade) * up});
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

	ModelMesh buildModelMesh(const TreeImpostor& imp, const TreeAtlas& atlas, const BillboardStyle& style, TreeDetail detail)
	{
		ModelMesh mesh;
		const auto [first, last] = imp.range(detail);
		for (size_t i = first; i < last; ++i)
			if (const AtlasRect* uv = atlas.rect(imp, i))
				appendCard(mesh, imp.cards[i], *uv, imp, style);
		return mesh;
	}
}

bool wantsBillboard(const TreeImpostor& tree, float scale, const TreeLodRules& rules)
{
	return !tree.cards.empty() && tree.top * scale >= rules.minHeight;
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
	const TreeAtlas& atlas, const BillboardStyle& style, const TreeLodRules& rules, TreeDetail detail)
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
