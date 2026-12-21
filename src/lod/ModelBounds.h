#pragma once
// Axis-aligned boxes of model geometry and how well two of them agree: the LOD audit's bounds
// measure and the choice among several LOD model files for one name (LodModels).
#include "Nif.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace lodlite::lod {

struct ModelBox {
	using P = std::array<float, 3>;
	P lo{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
	P hi{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
	void add(const P& p)
	{
		for (int i = 0; i < 3; ++i) {
			lo[i] = std::min(lo[i], p[i]);
			hi[i] = std::max(hi[i], p[i]);
		}
	}
	bool valid() const { return lo[0] <= hi[0]; }
	float diagonal() const { return valid() ? std::hypot(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]) : 0.0f; }
};

inline ModelBox boxOf(const std::vector<nif::Mesh>& meshes)
{
	ModelBox b;
	for (auto& m : meshes)
		for (auto& p : m.positions)
			b.add(p);
	return b;
}

// How far apart a LOD model and its full model may be and still match (the audit's tolerance, the
// pad of boxOverlap): 4% of the larger model, at least 16 units.
inline float fitTolerance(float sizeA, float sizeB) { return std::max(16.0f, 0.04f * std::max(sizeA, sizeB)); }

// Intersection over union of two boxes, each grown by pad on every side (flat shapes such as
// roads still have a volume, and offsets under the tolerance do not count).
inline float boxOverlap(const ModelBox& a, const ModelBox& b, float pad)
{
	if (!a.valid() || !b.valid())
		return 0;
	double inter = 1, va = 1, vb = 1;
	for (int i = 0; i < 3; ++i) {
		const double lo = std::max(a.lo[i], b.lo[i]) - pad, hi = std::min(a.hi[i], b.hi[i]) + pad;
		inter *= std::max(0.0, hi - lo);
		va *= double(a.hi[i] - a.lo[i]) + 2.0 * pad;
		vb *= double(b.hi[i] - b.lo[i]) + 2.0 * pad;
	}
	return float(inter / (va + vb - inter));
}

// Fraction of inner's padded box volume that lies inside outer's padded box.
inline float boxContained(const ModelBox& inner, const ModelBox& outer, float pad)
{
	if (!inner.valid() || !outer.valid())
		return 0;
	double inter = 1, vi = 1;
	for (int i = 0; i < 3; ++i) {
		const double lo = std::max(inner.lo[i] - pad, outer.lo[i] - pad);
		const double hi = std::min(inner.hi[i] + pad, outer.hi[i] + pad);
		inter *= std::max(0.0, hi - lo);
		vi *= double(inner.hi[i] - inner.lo[i]) + 2.0 * pad;
	}
	return vi > 0 ? float(inter / vi) : 0.0f;
}

}
