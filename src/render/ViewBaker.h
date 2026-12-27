#pragma once
// Renders a model from given directions with orthographic cameras: albedo, normals and
// depth per view. The same views feed billboards (stock engine) and impostors (lod/Impostors).
#include "Gpu.h"
#include "Image.h"
#include "Nif.h"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace lodlite::render {

using Vec3 = std::array<float, 3>;

// Camera looks along 'dir'; 'up' is image up. Model space, Z up.
struct View {
	Vec3 dir, up;
	Vec3 right() const;  // image right = dir x up
};

// What the image covers, in model units along right / up / dir (dir measured from the
// model origin). Pixels are square: (right-left)/width == (top-bottom)/height.
struct ViewRect {
	float left = 0, right = 0, bottom = 0, top = 0, zNear = 0, zFar = 0;
};

struct BakedView {
	View view;
	ViewRect rect;
	Image color;       // albedo RGB (dilated into empty pixels), A = coverage
	Image normal;      // view-space normal * 0.5 + 0.5 (x right, y up, z toward the camera), A = coverage
	FloatImage depth;  // distance along dir from the origin plane; rect.zFar where empty
};

struct BakeSettings {
	uint32_t maxSize = 512;   // pixels along the largest extent of any view
	uint32_t supersample = 4; // per axis
	uint32_t padding = 2;     // empty pixels around each view
	int dilatePasses = 16;
	bool greenUp = false;     // tangent-space normal maps: true = OpenGL (Y+), false = DirectX (Y-)
	// > 0: PBR albedo (nif::isPbrTexture) drawn as object LOD shows it, sampled^(1/gamma)
	// (lod::LodMaterials); 0: as sampled, which is linear and dark for PBR.
	float pbrAlbedoGamma = 0;
	// > 0: a pixel is covered once at least this share of its samples are, and then fully
	// (TexGen: 0.5 after MSAA): hard cut-outs like the alpha-tested full model. 0: alpha is
	// the covered share, soft edges.
	float coverageThreshold = 0;
	// Albedo darkened deep inside and low in the crown of leaf shapes (CrownShade.h), up to
	// this much. 0: off.
	float crownOcclusion = 0;
	// Blend [0..1] of smooth 3D crown-envelope outward/upward normals into alpha-tested leaf
	// shapes so distant billboards get cohesive 3D volume lighting even when a tree mod or
	// PBR patcher has flat-card or inverted-spire vertex normals. 0: raw mesh normals only.
	float crownNormalBlend = 0;
	// Light from straight above baked into the albedo, as in TexGen's billboards (the engine
	// lights tree cards with an up normal, so the shape of the crown must be in the image):
	// rgb *= lightAmbient + lightDirect * max(0, normal . up). 1 / 0: unlit.
	float lightAmbient = 1, lightDirect = 0;
	// > 0: image pixels per model unit; maxSize is then not used. Parts of one model baked in
	// several views keep one density this way.
	float pixelsPerUnit = 0;
	// Fixed box {min, max} the views cover instead of the meshes' own bounds: renders of
	// different meshes with the same box line up pixel for pixel.
	std::optional<std::array<Vec3, 2>> bounds;
	// Sphere {centre xyz, radius}: every view covers the same square around the centre (wins
	// over bounds). Impostor frames: one size, the centre in the middle of each.
	std::optional<std::array<float, 4>> sphere;
};

// A view that draws only part of the model: the image covers those triangles, while crown shading
// and crown normals still come from the whole model.
struct PartView {
	View view;
	std::vector<std::vector<uint32_t>> triangles;  // per mesh, indices into Mesh::triangles; empty: the whole model
	// > 0: instead of BakeSettings::coverageThreshold, the cut that leaves as many covered pixels as
	// the part's exact coverage times this. Thin leaves neither vanish nor swell. Always full alpha.
	float coverageGain = 0;
};

// Data-relative path ("textures\\x.dds") -> file bytes.
using TextureReader = std::function<std::optional<std::vector<uint8_t>>(const std::string&)>;

class ViewBaker {
public:
	ViewBaker(Gpu& gpu, TextureReader read);
	~ViewBaker();
	ViewBaker(const ViewBaker&) = delete;
	ViewBaker& operator=(const ViewBaker&) = delete;

	// One image set per view; pixel density is shared by all views of the model.
	std::vector<BakedView> bake(const std::vector<nif::Mesh>& meshes, const std::vector<View>& views, const BakeSettings& settings);
	// The same for parts of the model. A part that draws nothing gives an image with no coverage.
	std::vector<BakedView> bakeParts(const std::vector<nif::Mesh>& meshes, const std::vector<PartView>& parts, const BakeSettings& settings);

	// Texture paths that could not be read or decoded so far (reported, drawn white / flat).
	const std::vector<std::string>& missingTextures() const;

private:
	struct State;
	std::unique_ptr<State> s_;
};

}
