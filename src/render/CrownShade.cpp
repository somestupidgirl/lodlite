#include "CrownShade.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace lodlite::render {

namespace {
	float smoothstep(float e0, float e1, float x)
	{
		const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
		return t * t * (3 - 2 * t);
	}
}

bool isLeafMesh(const nif::Material& m) { return m.hasAlpha && (m.alphaFlags & 0x201); }  // alpha test or blend

CrownInfo crownBounds(const std::vector<nif::Mesh>& meshes)
{
	CrownInfo info;
	info.lo = {1e30f, 1e30f, 1e30f};
	info.hi = {-1e30f, -1e30f, -1e30f};
	for (auto& m : meshes)
		if (isLeafMesh(m.material))
			for (auto& p : m.positions) {
				info.valid = true;
				for (int c = 0; c < 3; ++c)
					info.lo[c] = std::min(info.lo[c], p[c]), info.hi[c] = std::max(info.hi[c], p[c]);
			}
	if (info.valid) {
		for (int c = 0; c < 3; ++c) {
			info.centre[c] = (info.lo[c] + info.hi[c]) / 2;
			info.radius[c] = std::max((info.hi[c] - info.lo[c]) / 2, 1.0f);
		}
		// Each leaf counts at the levels around it, so sparse crowns leave no gaps between whorls.
		// Seen from any side, leaves at mean radius r lie 2/pi r from the centre line on average;
		// spread evenly from edge to edge they would lie at half the reach.
		constexpr float kReachPerRadius = 4 / std::numbers::pi_v<float>;
		const float height = std::max(info.hi[2] - info.lo[2], 1.0f), widest = std::max(info.radius[0], info.radius[1]);
		std::array<double, CrownInfo::kLevels> sum{}, count{};
		for (auto& m : meshes)
			if (isLeafMesh(m.material))
				for (auto& p : m.positions) {
					const float at = (p[2] - info.lo[2]) / height * (CrownInfo::kLevels - 1), r = std::hypot(p[0] - info.centre[0], p[1] - info.centre[1]);
					for (int l = std::max(0, static_cast<int>(std::ceil(at - 1.5f))); l <= std::min<int>(CrownInfo::kLevels - 1, static_cast<int>(at + 1.5f)); ++l)
						sum[l] += r, ++count[l];
				}
		for (size_t l = 0; l < info.reach.size(); ++l)
			info.reach[l] = std::max(count[l] > 0 ? static_cast<float>(sum[l] / count[l]) * kReachPerRadius : 0.0f, 0.05f * widest);
	}
	return info;
}

std::vector<std::vector<float>> crownShade(const std::vector<nif::Mesh>& meshes, float strength)
{
	std::vector<std::vector<float>> out;
	for (auto& m : meshes)
		out.emplace_back(m.positions.size(), 1.0f);
	if (strength <= 0)
		return out;

	const CrownInfo crown = crownBounds(meshes);
	if (!crown.valid)
		return out;
	for (size_t mi = 0; mi < meshes.size(); ++mi)
		for (size_t i = 0; i < meshes[mi].positions.size(); ++i) {
			const auto& p = meshes[mi].positions[i];
			float q[3], len2 = 0;
			for (int c = 0; c < 3; ++c) {
				q[c] = (p[c] - crown.centre[c]) / crown.radius[c];
				len2 += q[c] * q[c];
			}
			// Depth: 0 on the crown's ellipsoid and outside it, 1 at its centre. Low: 0 at
			// mid height and above, 1 at the crown's bottom and below (trunk under the crown).
			const float depth = smoothstep(0.0f, 0.7f, 1.0f - std::sqrt(len2));
			const float low = std::clamp(-q[2], 0.0f, 1.0f);
			out[mi][i] = 1.0f - strength * std::clamp(0.7f * depth + 0.3f * low, 0.0f, 1.0f);
		}
	return out;
}

}
