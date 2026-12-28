#pragma once
// How bright a tree looks in game, full model and LOD cards alike. The two are drawn by different
// shaders: a full tree lets light through its leaves and has highlights, object LOD has neither, so
// cards that carry the tree's true colours are too dark. Measured here with the game's formulas
// (render/GameShading).
#include "TreeImpostors.h"
#include "ViewBaker.h"

#include <algorithm>
#include <array>
#include <vector>

namespace lodlite::lod {

using Rgb = std::array<double, 3>;

// Lights a tree is judged under: overcast first, then the sun low and high, each from behind the
// viewer, from the right, from behind the tree and from the left.
const std::vector<render::GameLight>& treeLights();
// Level views from four sides.
const std::vector<render::View>& treeLightViews();

// Mean lit colour of the covered pixels per light, over all views; per surface. In the space the
// shaders add light up in: a factor on the texture's colour is the same factor here, and a few white
// glints do not outweigh the leaves. Pixels = 0: none seen.
struct TreeLight {
	struct Surface {
		std::vector<Rgb> light;  // as treeLights()
		double pixels = 0;
	};
	Surface leaf, wood, all;
};
TreeLight measureLight(render::ViewBaker& baker, const std::vector<nif::Mesh>& meshes, const render::ShadeSettings& settings);

double luminance(const Rgb& c);

// TreeCard::lean for the leaves of a tree that looks like this, with normals baked at 'crownLift'
// (BakeSettings).
float leafLean(const TreeLight& model, float crownLift);

// Vertex colour of a card at height z: a little darker at the foot, where the tree meets the ground.
// Kept near white: Community Shaders' Skylighting takes dark vertex colours for occlusion.
inline constexpr float kCardBrightness = 0.93f, kCardFootShade = 0.85f;
inline float cardShade(float z, const TreeImpostor& tree)
{
	const float up = std::clamp((z - tree.bottom) / std::max(tree.top - tree.bottom, 1.0f), 0.0f, 1.0f);
	return kCardFootShade + (1 - kCardFootShade) * up;
}

// Scales the colours of the tree's cards [first, last), leaves and wood apart, so that over all lights
// and sides object LOD draws them as bright and in the same tint as the game draws the model.
void matchLight(TreeImpostor& tree, size_t first, size_t last, const TreeLight& model);

// Community Shaders' "Vertex AO Strength" as the user has it (SettingsUser.json); its default without.
float pbrVertexOcclusion(const vfs::AssetSource& assets);

}
