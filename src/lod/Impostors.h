#pragma once
// Octahedral impostors: a model rendered from N x N directions over the upper hemisphere (a
// hemi-octahedral grid) and packed into one sheet. At runtime one camera-facing quad per object
// blends the three frames nearest the view direction, each reprojected onto its own frame plane
// (the technique of Shaderbits' octahedral impostors, written our way). This module is the bake
// and a CPU reference of the runtime blend: the shader port is checked against it.
#include "LodMaterials.h"
#include "ViewBaker.h"

#include <array>
#include <optional>
#include <vector>

namespace lodlite::lod {

using render::Vec3;

// Grid coordinates in [0,1]^2 <-> unit directions with z >= 0 (from the object to the camera).
std::array<float, 2> hemiOctEncode(const Vec3& toCamera);
Vec3 hemiOctDecode(float u, float v);

// Image basis seen from 'toCamera': up is world Z flattened onto the view plane (world Y close to
// the zenith), right = dir x up with dir = -toCamera. The shader builds frames and the quad with
// the same rule.
render::View impostorView(const Vec3& toCamera);

// Frame (x, y) of an N x N grid is seen from hemiOctDecode(x / (N-1), y / (N-1)); index y * N + x.
// Frames on the grid edge lie on the horizon.
std::vector<render::View> impostorViews(int frames);

struct ImpostorBakeConfig {
	int frames = 8;  // per side
	// image.maxSize is the frame side in pixels. Unlit (the runtime lights the baked normals), PBR
	// albedo as object LOD shows it, soft coverage (the runtime alpha-tests the blend of three frames).
	render::BakeSettings image = [] {
		render::BakeSettings s;
		s.maxSize = 96;
		s.pbrAlbedoGamma = 1.5f;
		s.coverageThreshold = 0;
		return s;
	}();
};

struct ImpostorSheet {
	int frames = 0;
	uint32_t frameSize = 0;  // pixels per frame side
	Vec3 centre{};           // model space: the bounding sphere's centre
	float boundRadius = 0;   // the bounding sphere's radius
	float radius = 0;        // half the side each frame covers, model units (padding included)
	float top = 0;           // highest vertex, model-space Z (which trees get LOD: TreeLodRules)
	render::Image albedo;    // RGB albedo, A = coverage; frame (x, y) at pixel (x, y) * frameSize
	// RGB = model-space normal * 0.5 + 0.5; A = depth toward the camera, 0.5 on the plane
	// through the centre, 1 / 0 at +/- radius (0.5 where empty, so lookups near an edge stay put).
	render::Image normal;
};

// nullopt when the model draws nothing.
std::optional<ImpostorSheet> bakeImpostor(render::ViewBaker& baker, const std::vector<nif::Mesh>& meshes, const ImpostorBakeConfig& cfg);

// The runtime blend on the CPU: what the quad shows from 'toCamera' (below the horizon: seen
// from the horizon), size x size pixels over [-radius, radius] in impostorView(toCamera)'s basis.
// RGB albedo (coverage-weighted over the frames), A = coverage. parallaxSteps: times each frame's lookup is moved along the view ray to
// the depth it finds there (0: flat frames).
render::Image renderImpostor(const ImpostorSheet& sheet, const Vec3& toCamera, uint32_t size, int parallaxSteps = 1);

}
