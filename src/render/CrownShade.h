#pragma once
// Crown occlusion for tree bakes. Leaves deep inside a crown, or low in it, get less
// skylight: the light comes through fewer leaves. LOD billboards cannot shadow themselves
// in game, so without this a crown bakes as an even ball of its brightest colour.
// The crown is the box of the alpha-tested (leaf) shapes. SpeedTree shades this way too.
#include "Nif.h"

#include <array>
#include <vector>

namespace lodlite::render {

struct CrownInfo {
	static constexpr size_t kLevels = 16;
	bool valid = false;
	std::array<float, 3> lo{}, hi{}, centre{}, radius{};
	std::array<float, kLevels> reach{};  // from lo to hi: half the width leaves would fill there if spread evenly
};

bool isLeafMesh(const nif::Material& m);
CrownInfo crownBounds(const std::vector<nif::Mesh>& meshes);

// Per mesh, per vertex: albedo factor in [1 - strength, 1]. All 1 when no mesh is
// alpha-tested (no crown) or strength is 0.
std::vector<std::vector<float>> crownShade(const std::vector<nif::Mesh>& meshes, float strength);

}
