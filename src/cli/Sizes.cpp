#include "Cli.h"
#include "WorldInputs.h"

#include "Gpu.h"
#include "ImageIo.h"
#include "ObjectChunk.h"
#include "TreeImpostors.h"
#include "ViewBaker.h"
#include "PbrPatcher.h"
#include "WorldLod.h"

#include <map>
#include <print>
#include <ranges>
#include <tuple>

namespace lodlite::cli {

// Per base at one level: what object LOD does with its refs (built / tree) and how big they are
// (LOD model bounds diagonal or tree impostor height, x ref scale), to tune size rules.
int sizes(const Args& a)
{
	const auto in = openWorld(a);
	if (!in)
		return 1;
	WorldAssets wa(*in, a);
	auto& assets = wa.assets;
	lod::MeshCache meshes(assets);
	const WorldRefs wr(*in, wa, a.level);
	auto gpu = render::Gpu::create();
	const auto pbr = lod::PbrPatcher::forPGLite(assets);
	lod::TreeImpostorCache cache(assets, *gpu, a.cache, treeBakeConfig(a, assets), pbr.get());

	struct Row {
		std::string kind, model;
		std::vector<float> sizes;
	};
	std::map<std::string, Row> rows;
	using K = lod::RefOutcome::Kind;
	for (auto& cr : wr.refs) {
		auto o = lod::classifyRef(wr.req, cr, wr.twins, meshes);
		if (!o || (o->kind != K::Built && o->kind != K::Tree))
			continue;
		float s = 0;
		if (o->kind == K::Built)
			s = meshes.size(o->model) * cr.ref->scale;
		else if (auto* imp = cache.get(o->base->model))
			s = imp->top * cr.ref->scale;
		auto& r = rows[o->base->editorId];
		r.kind = o->kind == K::Built ? "built" : "tree";
		r.model = o->kind == K::Built ? o->model : o->base->model;
		r.sizes.push_back(s);
	}
	std::println("kind\tbase\trefs\tmin\tmedian\tmax\tmodel");
	for (auto& [id, r] : rows) {
		std::ranges::sort(r.sizes);
		std::println("{}\t{}\t{}\t{:.0f}\t{:.0f}\t{:.0f}\t{}", r.kind, id, r.sizes.size(), r.sizes.front(), r.sizes[r.sizes.size() / 2], r.sizes.back(), r.model);
	}
	return 0;
}

}
