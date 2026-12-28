#include "TreeCloud.h"
#include "CrownShade.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <numeric>

namespace lodlite::lod {

namespace {
	using Vec = std::array<double, 3>;
	using Sym = std::array<std::array<double, 3>, 3>;  // symmetric

	constexpr double kNormalWeight = 0.35;   // a leaf's direction against its distance to the plane (in crown radii)
	constexpr double kUprightWeight = 0.30;  // cards lean upright: trees are mostly seen from the side
	constexpr double kCompactWeight = 0.10;  // a card keeps to one part of the crown: one that crosses all of it is a long slash seen edge-on
	constexpr double kLargePiece = 0.3;      // pieces over this share of the tree's size are not single leaf cards
	constexpr float kMaxCoverageGain = 1.5f;
	constexpr int kIterations = 25;

	Vec toVec(const std::array<float, 3>& p) { return {p[0], p[1], p[2]}; }
	Vec operator-(const Vec& a, const Vec& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
	double dot(const Vec& a, const Vec& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
	Vec cross(const Vec& a, const Vec& b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
	double length(const Vec& a) { return std::sqrt(dot(a, a)); }
	void addScaled(Vec& a, const Vec& b, double s)
	{
		for (int c = 0; c < 3; ++c)
			a[c] += b[c] * s;
	}
	void addOuter(Sym& m, const Vec& v, double s)
	{
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				m[r][c] += v[r] * v[c] * s;
	}

	struct Eigen {
		std::array<double, 3> values;  // ascending
		std::array<Vec, 3> vectors;
	};

	// Jacobi rotations.
	Eigen eigen(Sym a)
	{
		Sym v{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
		for (int sweep = 0; sweep < 16; ++sweep) {
			if (std::abs(a[0][1]) + std::abs(a[0][2]) + std::abs(a[1][2]) < 1e-15 * (std::abs(a[0][0]) + std::abs(a[1][1]) + std::abs(a[2][2]) + 1e-300))
				break;
			for (auto [p, q] : {std::pair{0, 1}, {0, 2}, {1, 2}}) {
				if (a[p][q] == 0)
					continue;
				const double theta = (a[q][q] - a[p][p]) / (2 * a[p][q]);
				const double t = (theta >= 0 ? 1 : -1) / (std::abs(theta) + std::sqrt(theta * theta + 1));
				const double c = 1 / std::sqrt(t * t + 1), s = t * c;
				for (int k = 0; k < 3; ++k) {
					const double x = a[k][p], y = a[k][q];
					a[k][p] = c * x - s * y, a[k][q] = s * x + c * y;
				}
				for (int k = 0; k < 3; ++k) {
					const double x = a[p][k], y = a[q][k];
					a[p][k] = c * x - s * y, a[q][k] = s * x + c * y;
				}
				for (int k = 0; k < 3; ++k) {
					const double x = v[k][p], y = v[k][q];
					v[k][p] = c * x - s * y, v[k][q] = s * x + c * y;
				}
			}
		}
		std::array<int, 3> order{0, 1, 2};
		std::ranges::sort(order, [&](int x, int y) { return a[x][x] < a[y][y]; });
		Eigen e;
		for (int i = 0; i < 3; ++i) {
			e.values[i] = a[order[i]][order[i]];
			e.vectors[i] = {v[0][order[i]], v[1][order[i]], v[2][order[i]]};
		}
		return e;
	}

	struct Random {
		uint64_t state = 0x9E3779B97F4A7C15ull;  // fixed: builds must repeat
		double next()
		{
			uint64_t z = (state += 0x9E3779B97F4A7C15ull);
			z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
			z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
			return static_cast<double>((z ^ (z >> 31)) >> 11) * 0x1.0p-53;
		}
	};

	struct Box {
		Vec lo{1e30, 1e30, 1e30}, hi{-1e30, -1e30, -1e30};
		void add(const Vec& p)
		{
			for (int c = 0; c < 3; ++c)
				lo[c] = std::min(lo[c], p[c]), hi[c] = std::max(hi[c], p[c]);
		}
	};

	struct TriangleRef {
		uint32_t mesh, triangle;
	};
	struct Triangle {
		Vec centre, normal;
		double area;
	};

	std::array<Vec, 3> corners(const std::vector<nif::Mesh>& meshes, TriangleRef t)
	{
		const auto& m = meshes[t.mesh];
		const auto& i = m.triangles[t.triangle];
		return {toVec(m.positions[i[0]]), toVec(m.positions[i[1]]), toVec(m.positions[i[2]])};
	}

	Triangle measure(const std::vector<nif::Mesh>& meshes, TriangleRef t)
	{
		const auto p = corners(meshes, t);
		Vec n = cross(p[1] - p[0], p[2] - p[0]);
		const double len = length(n);
		Vec c{};
		for (auto& q : p)
			addScaled(c, q, 1.0 / 3);
		if (len > 0)
			for (double& x : n)
				x /= len;
		return {c, n, len / 2};
	}

	// What is assigned to a card as a whole: a leaf card, a twig, or one triangle of a larger sheet.
	struct Leaf {
		std::vector<TriangleRef> triangles;
		Vec centre{}, normal{};
		double weight = 0;  // area
	};

	struct TreeParts {
		std::vector<Leaf> leaves;
		std::vector<TriangleRef> wood;
		Box box;
	};

	// Triangles connected through shared vertices, in mesh order.
	std::vector<std::vector<uint32_t>> pieces(const nif::Mesh& m)
	{
		std::vector<uint32_t> parent(m.positions.size());
		std::iota(parent.begin(), parent.end(), 0u);
		auto root = [&](uint32_t i) {
			while (parent[i] != i)
				i = parent[i] = parent[parent[i]];
			return i;
		};
		for (auto& t : m.triangles)
			for (int k = 1; k < 3; ++k)
				parent[root(t[k])] = root(t[0]);
		std::vector<uint32_t> slot(m.positions.size(), UINT32_MAX);
		std::vector<std::vector<uint32_t>> out;
		for (uint32_t t = 0; t < m.triangles.size(); ++t) {
			uint32_t& s = slot[root(m.triangles[t][0])];
			if (s == UINT32_MAX) {
				s = static_cast<uint32_t>(out.size());
				out.emplace_back();
			}
			out[s].push_back(t);
		}
		return out;
	}

	TreeParts splitTree(const std::vector<nif::Mesh>& meshes)
	{
		TreeParts parts;
		for (auto& m : meshes)
			for (auto& t : m.triangles)
				for (uint32_t i : t)
					parts.box.add(toVec(m.positions[i]));
		const Vec extent = parts.box.hi - parts.box.lo;
		const double size = std::max({extent[0], extent[1], extent[2]});

		auto addLeaf = [&](std::vector<TriangleRef> triangles) {
			Leaf leaf;
			std::vector<Vec> points;
			for (auto t : triangles) {
				const Triangle tri = measure(meshes, t);
				addScaled(leaf.centre, tri.centre, tri.area);
				leaf.weight += tri.area;
				for (auto& p : corners(meshes, t))
					points.push_back(p);
			}
			if (leaf.weight <= 1e-6)
				return;
			for (double& c : leaf.centre)
				c /= leaf.weight;
			Vec mean{};
			for (auto& p : points)
				addScaled(mean, p, 1.0 / points.size());
			Sym spread{};
			for (auto& p : points)
				addOuter(spread, p - mean, 1);
			leaf.normal = eigen(spread).vectors[0];
			leaf.triangles = std::move(triangles);
			parts.leaves.push_back(std::move(leaf));
		};

		for (uint32_t mi = 0; mi < meshes.size(); ++mi) {
			const auto& m = meshes[mi];
			const bool leafMesh = render::isLeafMesh(m.material);
			if (!leafMesh) {
				for (uint32_t t = 0; t < m.triangles.size(); ++t)
					parts.wood.push_back({mi, t});
				continue;
			}
			for (auto& piece : pieces(m)) {
				Box box;
				Vec mean{};
				for (uint32_t t : piece)
					for (auto& p : corners(meshes, {mi, t})) {
						box.add(p);
						addScaled(mean, p, 1.0 / (3.0 * piece.size()));
					}
				if (length(box.hi - box.lo) < kLargePiece * size) {
					std::vector<TriangleRef> refs;
					for (uint32_t t : piece)
						refs.push_back({mi, t});
					addLeaf(std::move(refs));
					continue;
				}
				// A large piece: a trunk in an alpha-tested shape (round, standing on the ground)
				// is wood and stays whole; anything else is a sheet of foliage, split up.
				Sym spread{};
				for (uint32_t t : piece)
					for (auto& p : corners(meshes, {mi, t}))
						addOuter(spread, p - mean, 1);
				const Eigen shape = eigen(spread);
				const bool round = shape.values[0] > 0.1 * shape.values[1];
				const bool slender = shape.values[1] < 0.1 * shape.values[2];
				const bool grounded = box.lo[2] < parts.box.lo[2] + 0.1 * extent[2];
				if (round && slender && grounded)
					for (uint32_t t : piece)
						parts.wood.push_back({mi, t});
				else
					for (uint32_t t : piece)
						addLeaf({{mi, t}});
			}
		}
		return parts;
	}

	struct Planes {
		std::vector<Vec> normals;
		std::vector<double> offsets;
		std::vector<Vec> middles;  // of the leaves on it
		std::vector<uint32_t> of;  // per leaf
		double error = 1e300;
	};

	// K-means where each centre is a plane with a middle; the best of several random starts.
	Planes fitPlanes(const std::vector<Leaf>& leaves, size_t count)
	{
		double total = 0;
		for (auto& l : leaves)
			total += l.weight;
		Vec centre{};
		for (auto& l : leaves)
			addScaled(centre, l.centre, l.weight / total);
		double radius2 = 0;
		for (auto& l : leaves)
			radius2 += dot(l.centre - centre, l.centre - centre) * l.weight / total;
		const double scale = 1 / std::max(std::sqrt(radius2), 1.0);

		std::vector<double> upTo;  // running weight
		for (double sum = 0; auto& l : leaves)
			upTo.push_back(sum += l.weight / total);
		Random random;
		auto pick = [&] {
			return std::min<size_t>(std::ranges::upper_bound(upTo, random.next() * upTo.back()) - upTo.begin(), leaves.size() - 1);
		};
		auto cost = [&](const Leaf& l, const Vec& n, double offset, const Vec& middle) {
			const double d = (dot(l.centre, n) - offset) * scale, a = dot(l.normal, n);
			const Vec away = l.centre - middle;
			return d * d + kNormalWeight * (1 - a * a) + kCompactWeight * dot(away, away) * scale * scale;
		};

		Planes best;
		const int starts = leaves.size() > 20000 ? 4 : 12;
		for (int start = 0; start < starts; ++start) {
			Planes p;
			for (size_t k = 0; k < count; ++k) {
				const Leaf& l = leaves[pick()];
				Vec n{l.normal[0], l.normal[1], l.normal[2] * 0.4};
				const double len = length(n);
				n = len > 1e-9 ? Vec{n[0] / len, n[1] / len, n[2] / len} : Vec{1, 0, 0};
				p.normals.push_back(n);
				p.offsets.push_back(dot(l.centre, n));
				p.middles.push_back(l.centre);
			}
			p.of.assign(leaves.size(), 0);
			auto assign = [&] {
				bool changed = false;
				for (size_t i = 0; i < leaves.size(); ++i) {
					uint32_t to = 0;
					double least = 1e300;
					for (size_t k = 0; k < count; ++k)
						if (const double c = cost(leaves[i], p.normals[k], p.offsets[k], p.middles[k]); c < least)
							least = c, to = static_cast<uint32_t>(k);
					changed |= to != p.of[i];
					p.of[i] = to;
				}
				return changed;
			};
			assign();
			for (int it = 0; it < kIterations; ++it) {
				std::vector<double> weight(count);
				std::vector<Vec> mean(count);
				for (size_t i = 0; i < leaves.size(); ++i) {
					weight[p.of[i]] += leaves[i].weight / total;
					addScaled(mean[p.of[i]], leaves[i].centre, leaves[i].weight / total);
				}
				std::vector<Sym> m(count);
				for (size_t k = 0; k < count; ++k)
					if (weight[k] > 0)
						for (double& c : mean[k])
							c /= weight[k];
				for (size_t i = 0; i < leaves.size(); ++i) {
					const double w = leaves[i].weight / total;
					Vec d = leaves[i].centre - mean[p.of[i]];
					for (double& c : d)
						c *= scale;
					addOuter(m[p.of[i]], d, w);
					addOuter(m[p.of[i]], leaves[i].normal, -kNormalWeight * w);
				}
				for (size_t k = 0; k < count; ++k) {
					if (weight[k] <= 0) {  // an empty card starts again on some leaf
						const Leaf& l = leaves[pick()];
						p.normals[k] = l.normal;
						p.offsets[k] = dot(l.centre, l.normal);
						p.middles[k] = l.centre;
						continue;
					}
					m[k][2][2] += kUprightWeight * weight[k];
					p.normals[k] = eigen(m[k]).vectors[0];
					p.offsets[k] = dot(mean[k], p.normals[k]);
					p.middles[k] = mean[k];
				}
				if (!assign())
					break;
			}
			p.error = 0;
			for (size_t i = 0; i < leaves.size(); ++i) {
				const Vec& n = p.normals[p.of[i]];
				p.error += leaves[i].weight / total * (cost(leaves[i], n, p.offsets[p.of[i]], p.middles[p.of[i]]) + kUprightWeight * n[2] * n[2]);
			}
			if (p.error < best.error)
				best = std::move(p);
		}
		return best;
	}

	// The view that looks along 'dir' with image up as close to world up as it can be.
	render::View viewAlong(const Vec& dir)
	{
		Vec right = cross(dir, {0, 0, 1});
		const double len = length(right);
		right = len > 0.05 ? Vec{right[0] / len, right[1] / len, right[2] / len} : Vec{1, 0, 0};
		Vec up = cross(right, dir);
		const double upLen = length(up);
		auto toFloat = [](const Vec& v, double s) { return render::Vec3{float(v[0] / s), float(v[1] / s), float(v[2] / s)}; };
		// right() is dir x up, so dir is rebuilt from the two when 'right' was the fallback.
		return {toFloat(cross({up[0] / upLen, up[1] / upLen, up[2] / upLen}, right), 1), toFloat(up, upLen)};
	}

	void addTriangles(render::PartView& part, size_t meshCount, const std::vector<TriangleRef>& triangles)
	{
		part.triangles.resize(meshCount);
		for (auto t : triangles)
			part.triangles[t.mesh].push_back(t.triangle);
	}

	double horizontal(const Vec& n) { return std::hypot(n[0], n[1]); }

	void addLeafCards(std::vector<TreeCloudCard>& out, const std::vector<nif::Mesh>& meshes, const std::vector<Leaf>& leaves, size_t count)
	{
		const Planes planes = fitPlanes(leaves, std::min(count, leaves.size()));
		Vec crown{};
		double total = 0;
		for (auto& l : leaves)
			addScaled(crown, l.centre, l.weight), total += l.weight;
		for (double& c : crown)
			c /= total;

		for (size_t k = 0; k < planes.normals.size(); ++k) {
			std::vector<TriangleRef> triangles;
			Vec centre{};
			double weight = 0;
			for (size_t i = 0; i < leaves.size(); ++i)
				if (planes.of[i] == k) {
					triangles.insert(triangles.end(), leaves[i].triangles.begin(), leaves[i].triangles.end());
					addScaled(centre, leaves[i].centre, leaves[i].weight);
					weight += leaves[i].weight;
				}
			if (triangles.empty())
				continue;
			for (double& c : centre)
				c /= weight;
			Vec dir = planes.normals[k];
			if (dot(centre - crown, dir) > 0)  // look inwards: the outer leaves are the ones seen
				dir = {-dir[0], -dir[1], -dir[2]};

			// Leaves lose area when they are laid flat on the card; seen from around the tree they
			// should cover what the real ones do.
			double real = 0, laid = 0;
			for (auto t : triangles) {
				const Triangle tri = measure(meshes, t);
				real += tri.area * horizontal(tri.normal);
				laid += tri.area * std::abs(dot(tri.normal, dir)) * horizontal(dir);
			}
			TreeCloudCard card;
			card.part.view = viewAlong(dir);
			card.part.coverageGain = laid > 0 ? std::clamp(static_cast<float>(real / laid), 1.0f, kMaxCoverageGain) : 1.0f;
			card.offset = static_cast<float>(dot(centre, toVec(card.part.view.dir)));
			addTriangles(card.part, meshes.size(), triangles);
			out.push_back(std::move(card));
		}
	}

	// Vertical planes crossing at the foot of the trunk. The trunk is on all of them, what
	// is further out (a branch, a second stem) on the nearest one, so it is not seen double.
	void addWoodCards(std::vector<TreeCloudCard>& out, const std::vector<nif::Mesh>& meshes, const std::vector<TriangleRef>& wood, int count)
	{
		std::vector<Triangle> tris;
		Box box;
		for (auto t : wood) {
			tris.push_back(measure(meshes, t));
			for (auto& p : corners(meshes, t))
				box.add(p);
		}
		const double base = box.lo[2] + 0.25 * (box.hi[2] - box.lo[2]);
		double core = 0.15 * std::max(box.hi[0] - box.lo[0], box.hi[1] - box.lo[1]);
		Vec foot{};
		double weight = 0;
		for (auto& t : tris)
			if (t.centre[2] <= base)
				addScaled(foot, t.centre, t.area), weight += t.area;
		if (weight > 0)
			foot = {foot[0] / weight, foot[1] / weight, 0};
		else
			foot = {(box.lo[0] + box.hi[0]) / 2, (box.lo[1] + box.hi[1]) / 2, 0};
		// Bark that faces away from the foot all around is one trunk, however thick: split between the
		// cards it would be hollow. Around several stems the directions cancel out.
		double outward = 0, radius = 0;
		for (auto& t : tris)
			if (t.centre[2] <= base) {
				const Vec from{t.centre[0] - foot[0], t.centre[1] - foot[1], 0};
				outward += dot(t.normal, from) / std::max(length(from), 1e-6) * t.area;
				radius += length(from) * t.area;
			}
		if (weight > 0 && std::abs(outward) > 0.5 * weight)
			core = std::max(core, 2 * radius / weight);

		std::vector<Vec> dirs;
		for (int k = 0; k < count; ++k) {
			const double a = 0.4 + k * std::numbers::pi / count;
			dirs.push_back({-std::sin(a), std::cos(a), 0});
		}
		std::vector<std::vector<TriangleRef>> shown(dirs.size());
		for (size_t i = 0; i < tris.size(); ++i) {
			const Vec from{tris[i].centre[0] - foot[0], tris[i].centre[1] - foot[1], 0};
			if (length(from) < core) {
				for (auto& s : shown)
					s.push_back(wood[i]);
				continue;
			}
			size_t nearest = 0;
			for (size_t k = 1; k < dirs.size(); ++k)
				if (std::abs(dot(from, dirs[k])) < std::abs(dot(from, dirs[nearest])))
					nearest = k;
			shown[nearest].push_back(wood[i]);
		}
		for (size_t k = 0; k < dirs.size(); ++k) {
			if (shown[k].empty())
				continue;
			TreeCloudCard card;
			card.part.view = viewAlong(dirs[k]);
			card.part.coverageGain = 1;
			card.offset = static_cast<float>(dot(foot, dirs[k]));
			card.wood = true;
			addTriangles(card.part, meshes.size(), shown[k]);
			out.push_back(std::move(card));
		}
	}
}

std::vector<TreeCloudCard> treeCloud(const std::vector<nif::Mesh>& meshes, const TreeCloudSettings& settings)
{
	const TreeParts parts = splitTree(meshes);
	std::vector<TreeCloudCard> out;
	if (!parts.leaves.empty() && settings.leafCards > 0)
		addLeafCards(out, meshes, parts.leaves, static_cast<size_t>(settings.leafCards));
	if (!parts.wood.empty() && settings.woodCards > 0)
		addWoodCards(out, meshes, parts.wood, settings.woodCards + (parts.leaves.empty() ? 1 : 0));
	return out;
}

}
