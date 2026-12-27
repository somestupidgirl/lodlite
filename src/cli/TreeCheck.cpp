#include "Cli.h"
#include "WorldInputs.h"

#include "Gpu.h"
#include "ImageIo.h"
#include "ImageOps.h"
#include "Nif.h"
#include "PbrPatcher.h"
#include "TreeAtlas.h"
#include "TreeBillboards.h"
#include "TreeImpostors.h"
#include "ViewBaker.h"
#include "WorldLod.h"
#include "util/Files.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <numbers>
#include <print>
#include <set>

namespace lodlite::cli {

namespace {
	constexpr int kYaws = 8;
	constexpr std::array<float, 2> kPitches = {8, 45};  // degrees down
	constexpr const char* kSheet = "textures\\lodlite\\treecheck.dds";

	std::vector<render::View> viewsAround()
	{
		std::vector<render::View> views;
		for (float pitch : kPitches)
			for (int k = 0; k < kYaws; ++k) {
				const float a = (k + 0.3f) * 2 * std::numbers::pi_v<float> / kYaws, b = pitch * std::numbers::pi_v<float> / 180;
				views.push_back({{std::sin(a) * std::cos(b), std::cos(a) * std::cos(b), -std::sin(b)}, {std::sin(a) * std::sin(b), std::cos(a) * std::sin(b), std::cos(b)}});
			}
		return views;
	}

	// The cards as the chunk build writes them, as meshes the baker can draw.
	std::vector<nif::Mesh> cardMeshes(const lod::TreeImpostorCache& cache, const lod::TreeAtlas& atlas, const std::string& model, lod::TreeDetail detail)
	{
		lod::BillboardStyle style;
		style.diffuse = kSheet;
		style.brightness = style.bottomShade = 1;
		style.brightnessVariance = 0;
		lod::TreeInstance at;
		at.model = model;
		at.pos = {0, 0, 0};
		at.rot = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
		lod::TreeLodRules rules;
		rules.minHeight = -1e30f;
		std::vector<nif::LodShape> shapes;
		lod::appendBillboards(shapes, {at}, cache, atlas, style, rules, detail);
		std::vector<nif::Mesh> out;
		for (auto& s : shapes) {
			nif::Mesh m;
			m.name = s.name;
			m.material.textures[0] = s.diffuse;
			m.material.hasAlpha = true;
			m.material.alphaFlags = 0x12EC;
			m.material.alphaThreshold = 128;
			m.positions = s.positions;
			m.normals = s.normals;
			m.uvs = s.uvs;
			m.triangles = s.triangles;
			out.push_back(std::move(m));
		}
		return out;
	}

	double covered(const render::Image& img)
	{
		double sum = 0;
		for (size_t i = 3; i < img.rgba.size(); i += 4)
			sum += img.rgba[i] / 255.0;
		return sum;
	}

	struct Cover {
		double side = 0, sideLow = 1e30, sideHigh = 0, above = 0;  // cards / model
	};
	Cover compare(const std::vector<render::BakedView>& model, const std::vector<render::BakedView>& cards)
	{
		Cover c;
		for (size_t i = 0; i < model.size(); ++i) {
			const double ratio = covered(cards[i].color) / std::max(covered(model[i].color), 1.0);
			if (i < kYaws) {
				c.side += ratio / kYaws;
				c.sideLow = std::min(c.sideLow, ratio), c.sideHigh = std::max(c.sideHigh, ratio);
			} else
				c.above += ratio / kYaws;
		}
		return c;
	}

	// Coverage over a sky colour, so the gaps show.
	render::Image overSky(const render::Image& src)
	{
		constexpr std::array<int, 3> sky = {150, 168, 186};
		render::Image out = src;
		for (size_t i = 0; i < out.rgba.size(); i += 4) {
			const int a = src.rgba[i + 3];
			for (int c = 0; c < 3; ++c)
				out.rgba[i + c] = static_cast<uint8_t>((src.rgba[i + c] * a + sky[c] * (255 - a)) / 255);
			out.rgba[i + 3] = 255;
		}
		return out;
	}
}

// Every tree of a world (or one model): the share of the view its cards cover against the full model,
// from around and from above. 1 is right; well over it is a tree that turned solid.
int treecheck(const Args& a)
{
	auto mo2 = openInputs(a);
	vfs::Mo2Assets assets(mo2, pluginNames(mo2.plugins()));
	std::set<std::string> models;
	if (!a.target.empty())
		models.insert(vfs::normalizePath(a.target));
	else {
		const auto in = openWorld(a);
		if (!in)
			return 1;
		WorldAssets wa(*in, a);
		lod::MeshCache meshes(wa.assets);
		const WorldRefs wr(*in, wa, 4);
		for (auto& cr : wr.refs)
			if (auto o = lod::classifyRef(wr.req, cr, wr.twins, meshes); o && o->kind == lod::RefOutcome::Kind::Tree)
				models.insert(vfs::normalizePath(o->base->model));
	}

	auto gpu = render::Gpu::create();
	const auto pbr = lod::PbrPatcher::forPGLite(assets);
	const lod::TreeBakeConfig cfg = treeBakeConfig(a);
	lod::TreeImpostorCache cache(assets, *gpu, a.cache, cfg, pbr.get());
	const auto views = viewsAround();
	// A name per run: two checks at once must not read each other's cards.
	const std::string stem = std::format("lodlite_treecheck_{:x}", std::chrono::steady_clock::now().time_since_epoch().count());
	const fs::path sheet = fs::temp_directory_path() / (stem + ".dds");

	std::string report = "model\tnear side\tlow\thigh\tnear above\tfar side\tlow\thigh\tfar above\tnear cards\tfar cards\tcard Mpx\n";
	std::vector<double> nearSide, farSide;
	size_t failed = 0;
	for (auto& model : models) {
		const lod::TreeImpostor* imp = cache.get(model);
		if (!imp) {
			std::println("no cards for {}", model);
			++failed;
			continue;
		}
		if (a.target.empty() && !lod::wantsBillboard(*imp, 1, {}))
			continue;  // too small for LOD at any usual scale
		const std::string path = model.starts_with("meshes\\") ? model : "meshes\\" + model;
		auto bytes = assets.read(path);
		auto meshes = bytes ? nif::readMeshes(*bytes) : std::nullopt;
		if (!meshes)
			continue;
		if (pbr)
			pbr->apply(*meshes, path);

		const auto atlas = lod::TreeAtlas::pack({imp});
		atlas.write(sheet, gpu.get());
		std::vector<uint8_t> sheetBytes = readFile(sheet);

		std::array<render::Vec3, 2> box{render::Vec3{1e30f, 1e30f, 1e30f}, render::Vec3{-1e30f, -1e30f, -1e30f}};
		for (auto& m : *meshes)
			for (auto& t : m.triangles)
				for (uint32_t i : t)
					for (int c = 0; c < 3; ++c)
						box[0][c] = std::min(box[0][c], m.positions[i][c]), box[1][c] = std::max(box[1][c], m.positions[i][c]);
		auto draw = [&](const std::vector<nif::Mesh>& what, uint32_t size) {
			render::ViewBaker baker(*gpu, [&](const std::string& p) -> std::optional<std::vector<uint8_t>> {
				return p == kSheet ? std::optional(sheetBytes) : assets.read(p);
			});
			render::BakeSettings s;
			s.maxSize = size;
			s.pbrAlbedoGamma = cfg.image.pbrAlbedoGamma;
			s.bounds = box;
			return baker.bake(what, views, s);
		};
		const auto nearMeshes = cardMeshes(cache, atlas, model, lod::TreeDetail::Near), farMeshes = cardMeshes(cache, atlas, model, lod::TreeDetail::Far);
		// About the size on screen where each level takes over.
		const Cover nearCover = compare(draw(*meshes, 192), draw(nearMeshes, 192)), farCover = compare(draw(*meshes, 64), draw(farMeshes, 64));
		nearSide.push_back(nearCover.side);
		farSide.push_back(farCover.side);
		size_t pixels = 0;
		for (auto& c : imp->cards)
			pixels += c.image.color.rgba.size() / 4;
		std::format_to(std::back_inserter(report), "{}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{}\t{}\t{:.2f}\n", model, nearCover.side,
			nearCover.sideLow, nearCover.sideHigh, nearCover.above, farCover.side, farCover.sideLow, farCover.sideHigh, farCover.above, imp->nearCount,
			imp->cards.size() - imp->nearCount, pixels / 1e6);

		if (!a.target.empty() && !a.out.empty()) {
			const auto full = draw(*meshes, 384), nearCards = draw(nearMeshes, 384), farCards = draw(farMeshes, 384);
			for (size_t view : {size_t{0}, size_t{2}, size_t{kYaws + 1}}) {
				std::vector<render::Image> row;
				for (auto* set : {&full, &nearCards, &farCards})
					row.push_back(overSky((*set)[view].color));
				render::savePng(render::hstack({&row[0], &row[1], &row[2]}), a.out / std::format("{}_{}.png", fs::path(model).stem().string(), view));
			}
		}
	}
	std::error_code ec;
	fs::remove(sheet, ec);
	fs::remove(fs::temp_directory_path() / (stem + "_n.dds"), ec);

	auto summary = [](std::vector<double> v) {
		std::ranges::sort(v);
		return v.empty() ? std::string("none") : std::format("median {:.2f}, 5% {:.2f}, 95% {:.2f}, max {:.2f}", v[v.size() / 2], v[v.size() / 20], v[v.size() * 19 / 20], v.back());
	};
	if (a.report.empty())
		std::print("{}", report);
	else
		writeFile(a.report, report);
	const auto& cs = cache.stats();
	std::println("{} baked in {:.1f} s, {} from cache; {} removed by a mod (empty model), {} failed", cs.baked, cs.bakeSeconds, cs.loaded, cs.emptyModels.size(), cs.failed);
	std::println("{} trees, {} without cards. Coverage against the model, near: {}; far: {}", nearSide.size(), failed, summary(nearSide), summary(farSide));
	return 0;
}

}
