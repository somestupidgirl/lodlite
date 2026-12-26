#include "AutoLod.h"

#include "MeshSimplify.h"
#include "util/Hash.h"
#include "vfs/AssetSource.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <format>

namespace lodlite::lod {

namespace {
	constexpr std::string_view kPrefix = "meshes\\lodlite\\auto\\";

	constexpr uint32_t kSlsf1Refraction = 0x00008000, kSlsf1FireRefraction = 0x00010000;
	constexpr uint32_t kSlsf1Decal = 0x04000000, kSlsf1DynamicDecal = 0x08000000;

	bool solid(const nif::Material& m)
	{
		if (m.shader != nif::Material::Shader::Lighting ||
			m.textures[0].empty() ||
			(m.flags1 & (kSlsf1Refraction | kSlsf1FireRefraction | kSlsf1Decal | kSlsf1DynamicDecal)))
			return false;
		const bool blended = m.hasAlpha && (m.alphaFlags & 1), tested = m.hasAlpha && (m.alphaFlags & 0x200);
		return !blended || tested;
	}

	double shapeArea(const nif::Mesh& m)
	{
		double area = 0.0;
		for (const auto& t : m.triangles) {
			if (t[0] >= m.positions.size() || t[1] >= m.positions.size() || t[2] >= m.positions.size())
				continue;
			const auto& a = m.positions[t[0]];
			const auto& b = m.positions[t[1]];
			const auto& c = m.positions[t[2]];
			const double ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2];
			const double vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
			const double cx = uy * vz - uz * vy, cy = uz * vx - ux * vz, cz = ux * vy - uy * vx;
			area += 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
		}
		return area;
	}

	nif::Mesh buildMeshFromSimplified(const nif::Mesh& m, const SimplifiedMesh& s)
	{
		nif::Mesh r;
		r.name = m.name;
		r.material = m.material;
		r.triangles = s.triangles;
		for (const uint32_t v : s.source) {
			r.positions.push_back(m.positions[v]);
			if (!m.normals.empty()) r.normals.push_back(m.normals[v]);
			if (!m.uvs.empty()) r.uvs.push_back(m.uvs[v]);
			if (!m.colors.empty()) r.colors.push_back(m.colors[v]);
		}
		return r;
	}

	// Largest dimension of the solid shapes' drawn vertices (model units).
	float largestDimension(const std::vector<nif::Mesh>& full)
	{
		std::array<float, 3> lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
		for (auto& m : full) {
			if (!solid(m.material))
				continue;
			for (auto& t : m.triangles)
				for (auto v : t)
					if (v < m.positions.size())
						for (int k = 0; k < 3; ++k) {
							lo[k] = std::min(lo[k], m.positions[v][k]);
							hi[k] = std::max(hi[k], m.positions[v][k]);
						}
		}
		return std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], 0.0f});
	}
}

uint64_t AutoLodConfig::key() const
{
	Fnv h;
	h.add(enabled).add(3);  // generator version (bump when simplifyModel changes); 3: area-weighted per-shape budgets, permissive + sloppy fallback, no refraction shapes; 2: budget by size class
	for (int i = 0; i < 4; ++i)
		h.add(minSize[i]).add(maxError[i]);
	for (auto& b : budgets) {
		h.add(b.maxSize);
		for (uint32_t t : b.triangles)
			h.add(t);
	}
	return h.h;
}

uint32_t AutoLodConfig::triangleBudget(int levelIdx, float size) const
{
	const auto it = std::ranges::find_if(budgets, [&](const BudgetClass& b) { return size <= b.maxSize; });
	return (it != budgets.end() ? *it : budgets.back()).triangles[std::clamp(levelIdx, 0, 3)];
}

bool autoLodCandidate(const world::BaseObject& base)
{
	using B = world::BaseKind;
	if (base.model.empty() || !(base.kind == B::Static || base.kind == B::MovableStatic || base.kind == B::Activator))
		return false;
	// Editor markers (XMarker, map and civil war markers) have models the game never draws.
	const std::string p = vfs::normalizePath(base.model);
	const std::string_view name = std::string_view(p).substr(p.find_last_of('\\') + 1);
	return !p.starts_with("markers\\") && !p.starts_with("meshes\\markers\\") && !name.starts_with("marker");
}

std::string autoLodPath(const std::string& fullModel, int levelIdx)
{
	std::string p = vfs::normalizePath(fullModel);
	if (p.starts_with("meshes\\"))
		p.erase(0, 7);
	return std::format("{}{}\\{}", kPrefix, levelIdx, p);
}

std::optional<std::pair<int, std::string>> parseAutoLodPath(const std::string& path)
{
	const std::string p = vfs::normalizePath(path);
	if (!p.starts_with(kPrefix) || p.size() < kPrefix.size() + 3 || p[kPrefix.size() + 1] != '\\')
		return std::nullopt;
	const int level = p[kPrefix.size()] - '0';
	if (level < 0 || level > 3)
		return std::nullopt;
	return std::pair{level, "meshes\\" + p.substr(kPrefix.size() + 2)};
}

std::vector<nif::Mesh> simplifyModel(const std::vector<nif::Mesh>& full, int levelIdx, const AutoLodConfig& cfg)
{
	levelIdx = std::clamp(levelIdx, 0, 3);
	struct Part {
		const nif::Mesh* mesh = nullptr;
		double area = 0.0;
	};
	std::vector<Part> parts;
	size_t inputTris = 0;
	double totalArea = 0.0;
	for (const auto& m : full) {
		if (!solid(m.material) || m.triangles.empty() || m.positions.empty())
			continue;
		const double a = shapeArea(m);
		parts.push_back({&m, a});
		inputTris += m.triangles.size();
		totalArea += a;
	}
	if (parts.empty())
		return {};

	const uint32_t budget = cfg.triangleBudget(levelIdx, largestDimension(full));
	const float baseError = cfg.maxError[levelIdx];

	// Models already within budget: gentle error-only pass without pruning whole parts.
	if (inputTris <= budget) {
		std::vector<nif::Mesh> out;
		out.reserve(parts.size());
		for (const auto& p : parts) {
			auto s = buildMeshFromSimplified(*p.mesh, simplifyMeshForLod(p.mesh->positions, p.mesh->triangles, 0, baseError, false));
			if (!s.triangles.empty())
				out.push_back(std::move(s));
		}
		return out;
	}

	// Over-budget models: drop microscopic detail shapes (<1.5% of total surface area, e.g. nails/rivets)
	// before simplifying, then allocate the triangle budget proportionally by surface area so big
	// structural surfaces (roofs, wheels, wagon frames) keep their silhouette instead of getting wiped
	// out by one dense sub-mesh.
	double maxPartArea = 0.0;
	for (const auto& p : parts)
		maxPartArea = std::max(maxPartArea, p.area);
	const double minKeepArea = totalArea * 0.015;
	std::vector<Part> kept;
	double keptArea = 0.0;
	for (const auto& p : parts) {
		if (p.area >= minKeepArea || p.area >= maxPartArea) {
			kept.push_back(p);
			keptArea += p.area;
		}
	}
	if (kept.empty())
		return {};

	auto runPass = [&](uint32_t passBudget, float err, bool sloppy) {
		std::vector<nif::Mesh> out;
		out.reserve(kept.size());
		size_t tris = 0;
		for (const auto& p : kept) {
			const double share = keptArea > 0.0 ? (p.area / keptArea) : (1.0 / static_cast<double>(kept.size()));
			const size_t target = std::min(p.mesh->triangles.size(), std::max<size_t>(12, static_cast<size_t>(std::lround(passBudget * share))));
			auto s = buildMeshFromSimplified(*p.mesh, simplifyMeshForLod(p.mesh->positions, p.mesh->triangles, target, err, sloppy));
			if (s.triangles.empty())
				continue;
			tris += s.triangles.size();
			out.push_back(std::move(s));
		}
		return std::pair{std::move(out), tris};
	};

	auto [out, triangles] = runPass(budget, baseError * 2.0f, true);
	if (triangles > budget && triangles > 0) {
		const uint32_t tighter = std::max<uint32_t>(32, static_cast<uint32_t>(static_cast<double>(budget) * budget / triangles));
		auto [out2, tris2] = runPass(tighter, baseError * 4.0f, true);
		if (!out2.empty() && tris2 < triangles) {
			out = std::move(out2);
			triangles = tris2;
		}
	}
	if (triangles <= cfg.budgets.back().triangles[levelIdx])
		return out;
	return {};
}

}
