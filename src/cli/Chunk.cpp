#include "Cli.h"
#include "WorldInputs.h"

#include "Gpu.h"
#include "ImageIo.h"
#include "Nif.h"
#include "ObjectChunk.h"
#include "ImpostorLod.h"
#include "LodOutput.h"
#include "TreeBillboards.h"
#include "TexGenRules.h"
#include "TreeImpostors.h"
#include "LodCover.h"
#include "PbrPatcher.h"
#include "PointIndex.h"
#include "WorldLod.h"
#include "esp/LoadOrder.h"
#include "vfs/Mo2Assets.h"
#include "world/Terrain.h"

#include <chrono>
#include <map>
#include <ostream>
#include <print>
#include <set>

namespace lodlite::cli {

namespace {

	using lod::PointIndex;

	std::vector<std::array<float, 3>> allPositions(const std::vector<nif::LodShape>& shapes)
	{
		std::vector<std::array<float, 3>> r;
		for (auto& s : shapes)
			r.insert(r.end(), s.positions.begin(), s.positions.end());
		return r;
	}

	// Text report: every static/tree ref in the chunk and what happened to it, then (with
	// an oracle) which of the oracle's shapes our chunk does not cover.
	void writeReport(const fs::path& path, const Args& a, const esp::LoadOrder& lo, const lod::ChunkStats& st,
		const std::vector<std::array<float, 3>>& ours, const std::vector<nif::Mesh>* theirs, const std::vector<nif::LodShape>& shapes)
	{
		std::optional<PointIndex> theirIdx;
		if (theirs) {
			std::vector<std::array<float, 3>> pts;
			for (auto& m : *theirs)
				pts.insert(pts.end(), m.positions.begin(), m.positions.end());
			theirIdx.emplace(pts);
		}
		// Share of a built ref's vertices that the oracle also has (within 8 units).
		auto oracleShare = [&](const lod::RefOutcome& o) -> std::string {
			if (!theirIdx || o.spans.empty())
				return "";
			std::vector<std::array<float, 3>> pts;
			for (auto& s : o.spans)
				pts.insert(pts.end(), shapes[s.shape].positions.begin() + s.first, shapes[s.shape].positions.begin() + s.first + s.count);
			return std::format("{:.0f}%", theirIdx->matched(pts, 8.0f, 400) * 100);
		};
		auto f = createFile(path);
		std::println(f, "lodlite object LOD report: {}.{}.{}.{} (cells x {}..{}, y {}..{})", a.world, a.level, a.x, a.y,
			a.x, a.x + a.level - 1, a.y, a.y + a.level - 1);
		std::println(f, "built: {} refs ({} large refs), {} shapes, {} vertices, {} triangles\n", st.refs, st.largeRefs, st.shapes, st.vertices, st.triangles);
		std::map<std::string, size_t> counts;
		for (auto& o : st.outcomes)
			++counts[outcomeName(o.kind)];
		for (auto& [k, n] : counts)
			std::println(f, "  {:5}  {}", n, k);
		for (auto& [file, n] : st.missingModels)
			std::println(f, "  missing file: meshes\\{} ({} refs)", file, n);
		for (auto& [file, n] : st.missingTextures)
			std::println(f, "  missing texture: {} ({} shapes)", file, n);
		if (st.flatNormalShapes)
			std::println(f, "  {} shapes without a normal map: given {}", st.flatNormalShapes, lod::kFlatNormalTexture);

		// Tab-separated: plugin and editor IDs are too long for fixed columns.
		std::println(f, "\nFormID\tworld\tplugin (winning)\tbase editor ID\tcx\tcy\tx\ty\tz\tlarge\tresult\tfrom\tLOD model\tfull model\tin oracle\tenable parent (~ opposite)");
		for (auto& o : st.outcomes) {
			const auto c = o.ref->cell();
			std::println(f, "{:08X}\t{}\t{}\t{}\t{}\t{}\t{:.0f}\t{:.0f}\t{:.0f}\t{}\t{}\t{}\t{}\t{}\t{}\t{}", o.id, o.world->editorId, lo.entry(o.ref->plugin).plugin.name(),
				o.base ? o.base->editorId : "", c[0], c[1], o.ref->pos[0], o.ref->pos[1], o.ref->pos[2], o.large ? "yes" : "", outcomeName(o.kind), o.source, o.model,
				o.base ? o.base->model : "", oracleShare(o),
				o.ref->enableParent ? std::format("{}{:08X}", (o.ref->enableParentFlags & 1) ? "~" : "", o.ref->enableParent) : "");
		}

		if (theirs) {
			PointIndex ourIdx(ours);
			std::println(f, "\nOracle shapes ({}) and how much of each our chunk covers (vertex within 8 units):", a.compare.string());
			std::println(f, "{:>8} {:>8} {:>7}  {:<22} {}", "verts", "covered", "%", "shape", "diffuse");
			for (auto& m : *theirs) {
				const double cov = ourIdx.matched(m.positions, 8.0f, 5000);
				std::println(f, "{:>8} {:>8.0f} {:>6.1f}%  {:<22} {}", m.positions.size(), cov * m.positions.size(), cov * 100, m.name, m.material.textures[0]);
			}
		}
		finishFile(f, path);
	}

}

// Builds one object-LOD chunk. With --compare <bto>, also picks the rotation convention
// that best matches that file and reports how much of each side the other covers.
int chunk(const Args& a)
{
	const WorldInputs in(a, true);
	for (auto& g : in.stats.skippedGenerated)
		std::println("ignored generated plugin {}", g);
	if (!hasWorld(in, a))
		return 1;
	const auto& mo2 = in.mo2;
	const auto& lo = in.lo;
	const auto& model = in.model;
	const uint32_t worldId = in.worldId;
	const auto* w = in.world;
	for (auto& c : lod::childWorldLod(model, worldId))
		std::println("child worldspace {} (PNAM flags 0x{:02X}): {} ({} of {} object-LOD refs repeat a parent ref{})", c.world->editorId,
			c.world->parentFlags, c.merged ? "merged into LOD" : c.world->parentFlags & world::kParentUseLod ? "copy of the parent area, own LOD" : "own LOD",
			c.twins, c.candidates, c.droppedOutliers ? std::format(", {} stray refs outside city skipped", c.droppedOutliers) : "");
	const auto merged = lod::mergedChildren(model, worldId);
	const auto names = pluginNames(in.files);
	vfs::Mo2Assets assets(mo2, names);
	const auto texGen = loadTexGen(a, mo2, assets, names);
	const auto pbr = lod::PbrPatcher::forPGLite(assets);
	lod::FullModelMaterials materials(assets, texGen ? &*texGen : nullptr, pbr.get());
	lod::AutoLodConfig autoLod;
	autoLod.enabled = a.autoLod;
	lod::MeshCache meshes(assets, &materials, &autoLod);
	const auto t0 = std::chrono::steady_clock::now();
	auto lodModels = lod::LodModelIndex::build(assets, a.lodPickFit);
	std::println("LOD models by file name: {} files for {} full-model names ({:.1f} s)", lodModels.files(), lodModels.names(),
		secondsSince(t0));
	const auto terrain = world::Terrain::build(lo, worldId);
	const lod::CoverIndex covers(model, meshes);
	std::println("directional materials: {} snow, {} ash", covers.count(lod::Cover::Snow), covers.count(lod::Cover::Ash));
	lod::ChunkRequest req{&model, w, merged, &lodModels, &assets, a.level, a.x, a.y, {}, nullptr, &terrain, &covers};
	const auto ring = a.largeRefs == lod::LargeRefMode::Ring ? lod::ringRefs(model, *w) : std::unordered_set<uint32_t>{};
	req.largeRefs = &lod::largeRefSet(a.largeRefs, *w, ring);
	req.autoLod = &autoLod;
	req.ultraTrees = std::ranges::contains(a.ultraTrees, a.level);
	req.tree3dMinHeight = lod::TreeLodRules{}.minHeight;
	req.treeBrightness = {a.crownBrightness, a.trunkBrightness, a.flatTrunkBrightness};
	std::println("{}: {} refs in -LargeRef shapes ({}; RNAM lists {}, engine keeps {})", a.world, req.largeRefs->size(),
		a.largeRefs == lod::LargeRefMode::Ring ? "mid ring" : "engine", w->listedLargeRefs.size(), w->largeRefs.size());
	for (auto& o : in.stats.worldOverrides)
		if (o.find(": " + a.world + " (") != std::string::npos && o.find("(0 large") == std::string::npos)
			std::println("  WRLD {}", o);

	std::optional<std::vector<nif::Mesh>> theirs;
	if (!a.compare.empty()) {
		theirs = nif::readMeshes(readFile(a.compare));
		if (!theirs) {
			std::println("cannot read {}", a.compare.string());
			return 1;
		}
		std::vector<std::array<float, 3>> theirPts;
		size_t theirLarge = 0;
		for (auto& m : *theirs) {
			theirPts.insert(theirPts.end(), m.positions.begin(), m.positions.end());
			theirLarge += m.name.ends_with("-LargeRef") ? m.positions.size() : 0;
		}
		PointIndex theirIdx(theirPts);
		std::println("theirs: {} shapes, {} vertices ({} in -LargeRef shapes)", theirs->size(), theirPts.size(), theirLarge);
		double best = -1;
		lod::RotationConvention chosen;
		for (auto& rc : lod::RotationConvention::all()) {
			req.rotation = rc;
			const double m = theirIdx.matched(allPositions(lod::buildObjectChunk(req, meshes)), 2.0f, 4000);
			std::println("  rotation {}: {:.1f}% of our vertices within 2 units of theirs", rc.name(), m * 100);
			if (m > best) {
				best = m;
				chosen = rc;
			}
		}
		req.rotation = chosen;
		auto shapes = lod::buildObjectChunk(req, meshes);
		auto ours = allPositions(shapes);
		PointIndex ourIdx(ours);
		std::println("best rotation {}: ours within 1 unit {:.1f}% / 8 units {:.1f}%; theirs covered by ours (8 units) {:.1f}%",
			chosen.name(), theirIdx.matched(ours, 1.0f) * 100, theirIdx.matched(ours, 8.0f) * 100, ourIdx.matched(theirPts, 8.0f) * 100);
	}

	std::unique_ptr<render::Gpu> gpu;
	lod::TilingLodTextureStats opaqueTiling;
	if (!a.out.empty()) {
		const lod::ChunkPlan plan = lod::planChunk(req, meshes, false);
		if (!plan.opaqueTilingSources.empty()) {
			if (!gpu)
				gpu = render::Gpu::create();
			const auto pbrTone = lod::detectPbrLodTone(assets);
			opaqueTiling = lod::writeOpaqueTilingLodTextures(plan.opaqueTilingSources, assets, a.out, gpu.get(), 0, pbrTone);
			req.opaqueTilingTextures = &opaqueTiling.ready;
		}
	}

	lod::ChunkStats st;
	std::println("building chunk {}.{}.{}.{}...", a.world, a.level, a.x, a.y);
	const auto tb = std::chrono::steady_clock::now();
	auto shapes = lod::buildObjectChunk(req, meshes, &st);
	std::println("built in {:.1f} s", secondsSince(tb));
	std::optional<lod::TreeAtlas> treeAtlas;
	std::unique_ptr<lod::ImpostorSet> impostors;
	const std::string atlasPath = lod::treeAtlasPath(a.world);
	if (a.trees && a.impostors && !st.trees.empty()) {
		gpu = render::Gpu::create();
		lod::ImpostorLodConfig cfg;
		if (a.views > 1)
			cfg.bake.frames = a.views;
		if (a.size)
			cfg.bake.image.maxSize = static_cast<uint32_t>(a.size);
		impostors = std::make_unique<lod::ImpostorSet>(assets, *gpu, cfg, pbr.get());
		const auto is = lod::appendImpostorTrees(shapes, st.trees, *impostors, lod::BillboardStyle{});
		auto& cs = impostors->stats();
		std::println("impostor trees ({}, {}x{} frames of {} px): {} trees from {} models, {} below {:.0f} units, {} without sheet; {} sheets baked in {:.1f} s, {} empty models, {} failed",
			gpu->adapterName(), cfg.bake.frames, cfg.bake.frames, cfg.bake.image.maxSize, is.trees, is.models, is.small, cfg.rules.minHeight, is.skipped, cs.baked,
			cs.bakeSeconds, cs.empty, cs.failed);
		for (auto& t : impostors->missingTextures())
			std::println("  missing texture {}", t);
		for (auto& m : cs.failedModels)
			std::println("  no sheet for {}", m);
	}
	else if (a.trees && !st.trees.empty()) {
		gpu = render::Gpu::create();
		lod::TreeImpostorCache cache(assets, *gpu, a.cache, treeBakeConfig(a, assets), pbr.get());
		const lod::TreeLodRules rules;
		const auto used = lod::billboardSet(st.trees, cache, rules);
		std::set<std::string> models;
		for (auto& t : st.trees)
			models.insert(t.model);
		auto& cs = cache.stats();
		std::println("tree impostors ({}): {} models, {} baked in {:.1f} s, {} from cache, {} removed by a mod (empty model), {} failed", gpu->adapterName(),
			models.size(), cs.baked, cs.bakeSeconds, cs.loaded, cs.emptyModels.size(), cs.failed);
		for (auto& t : cache.missingTextures())
			std::println("  missing texture {}", t);
		for (auto& m : cs.failedModels)
			std::println("  no impostor for {}", m);
		treeAtlas = lod::TreeAtlas::pack(used);
		lod::BillboardStyle style;
		style.diffuse = atlasPath;
		style.normal = lod::treeAtlasPagePath(atlasPath, 0, true);
		const auto detail = a.level == 4 ? lod::TreeDetail::Near : lod::TreeDetail::Far;
		const auto bs = lod::appendBillboards(shapes, st.trees, cache, *treeAtlas, style, rules, detail);
		std::println("tree billboards: {} trees from {} models, {} tris ({} quad-eq); {} below {:.0f} units, {} without impostor; atlas {} page(s) ({}x{})",
			bs.trees, used.size(), bs.triangles, bs.quads, bs.small, rules.minHeight, bs.skipped, treeAtlas->pageCount(), treeAtlas->width(), treeAtlas->height());
	}
	if (a.trees && !st.trees.empty()) {
		st.shapes = shapes.size();
		st.vertices = st.triangles = 0;
		for (auto& s : shapes) {
			st.vertices += s.positions.size();
			st.triangles += s.triangles.size();
		}
	}
	std::println("chunk {}.{}.{}.{}: {} refs ({} large), {} shapes, {} vertices, {} triangles ({} under ground or water clipped)",
		a.world, a.level, a.x, a.y, st.refs, st.largeRefs, st.shapes, st.vertices, st.triangles, st.clippedTriangles);
	if (!a.report.empty()) {
		writeReport(a.report, a, lo, st, allPositions(shapes), theirs ? &*theirs : nullptr, shapes);
		std::println("report {}", a.report.string());
	}
	if (!a.out.empty()) {  // a mod folder: Data-relative paths below it
		lod::markLodOutput(a.out);  // never read back as an input
		const fs::path bto = pathBelow(a.out, lod::objectChunkPath(a.world, a.level, a.x, a.y));
		auto bytes = nif::writeObjectLod(shapes, lod::chunkCorner(a.x, a.y), lod::chunkScale(a.level), lod::chunkSegmentCount(a.level));
		writeFile(bto, bytes);
		std::println("wrote {} ({} bytes)", bto.string(), bytes.size());
		if (treeAtlas) {
			const fs::path tex = pathBelow(a.out, atlasPath);
			treeAtlas->write(tex, gpu.get());
			std::println("wrote {} (+ _n)", tex.string());
		}
		if (impostors)
			std::println("wrote {} impostor sheets (+ _n) to {}", impostors->write(a.out, gpu.get()), pathBelow(a.out, lod::kImpostorTextures).string());
		if (!gpu)
			gpu = render::Gpu::create();  // BC7 on the CPU takes minutes per texture
		std::println("writing PBR albedo LOD copies ({} sources)...", materials.pbrSources().size());
		const auto pbrTone = lod::detectPbrLodTone(assets);
		const auto pt = lod::writePbrLodTextures(materials.pbrSources(), assets, a.out, gpu.get(), 0, pbrTone);
		std::println("PBR albedo LOD copies: {} written, {} unchanged, {} failed", pt.written, pt.unchanged, pt.failed);
		if (opaqueTiling.written || opaqueTiling.unchanged || opaqueTiling.failed)
			std::println("opaque tiling LOD diffuses: {} written, {} unchanged, {} failed", opaqueTiling.written, opaqueTiling.unchanged, opaqueTiling.failed);
		if (texGen) {
			const auto tg = lod::writeTexGenTextures(materials.texGenTextures(), *texGen, assets, a.out, gpu.get(), pbrTone);
			std::println("stitched LOD textures: {} written, {} unchanged, {} failed{}", tg.written, tg.unchanged, tg.failed,
				tg.failedPaths.empty() ? "" : ", e.g. " + tg.failedPaths.front());
		}
		if (lod::writeFlatNormalTexture(a.out))
			std::println("wrote {}", lod::kFlatNormalTexture);
	}
	return 0;
}

}
