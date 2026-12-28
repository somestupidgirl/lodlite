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
#include "TreeLight.h"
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
			m.material.textures[1] = s.normal;
			m.material.flags2 = s.flags2;
			m.material.hasAlpha = true;
			m.material.alphaFlags = 0x12EC;
			m.material.alphaThreshold = 128;
			m.positions = s.positions;
			m.normals = s.normals;
			m.uvs = s.uvs;
			m.colors = s.colors;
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

	// Brightness of the cards against the model (linear, 1 is right).
	struct Light {
		double overcast = 0, front = 0, side = 0, back = 0;  // where the sun is: behind the viewer, beside, behind the tree
		double sunny() const { return std::cbrt(front * side * back); }
	};
	Light compareLight(const lod::TreeLight& model, const lod::TreeLight& cards)
	{
		auto sum = [](const lod::TreeLight& t, std::initializer_list<size_t> lights) {
			double s = 0;
			for (size_t l : lights)
				s += lod::luminance(t.all.light[l]);
			return s;
		};
		auto ratio = [&](std::initializer_list<size_t> lights) { return sum(cards, lights) / std::max(sum(model, lights), 1e-9); };
		return {ratio({0}), ratio({1, 5}), ratio({2, 4, 6, 8}), ratio({3, 7})};
	}

	// How different two lit renders look, 0 to 1: contrast in screen brightness that is on one and not
	// the other, over the pixels either covers. Blurred by a pixel or two first, so that single leaves
	// need not line up but a streak, a hard edge between two cards or a missing branch counts.
	double lookError(const render::LitImage& a, const render::LitImage& b)
	{
		const int w = static_cast<int>(a.width), h = static_cast<int>(a.height);
		std::vector<float> diff(a.rgb.size());
		std::vector<float> either(a.rgb.size());
		auto screen = [](const render::LitImage& img, size_t i) {
			const auto& c = img.rgb[i];
			return img.surface[i] == render::LitImage::None ? 0.65f : std::pow(std::clamp(static_cast<float>(lod::luminance({c[0], c[1], c[2]})) * 1.6f, 0.0f, 1.0f), 1 / 2.2f);
		};
		for (size_t i = 0; i < diff.size(); ++i) {
			diff[i] = screen(a, i) - screen(b, i);
			either[i] = a.surface[i] != render::LitImage::None || b.surface[i] != render::LitImage::None ? 1.0f : 0.0f;
		}
		double sum = 0, pixels = 0;
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x) {
				if (either[size_t(y) * w + x] == 0)
					continue;
				float blurred = 0;
				for (int dy = -2; dy <= 2; ++dy)
					for (int dx = -2; dx <= 2; ++dx)
						if (x + dx >= 0 && x + dx < w && y + dy >= 0 && y + dy < h)
							blurred += diff[size_t(y + dy) * w + x + dx] / 25;
				sum += blurred * blurred;
				++pixels;
			}
		return pixels > 0 ? std::sqrt(sum / pixels) : 0;
	}

	// A lit render as a screen would show it, over a sky colour so the gaps show.
	render::Image overSky(const render::LitImage& src)
	{
		constexpr std::array<uint8_t, 4> sky = {150, 168, 186, 255};
		render::Image out(src.width, src.height);
		for (size_t i = 0; i < src.rgb.size(); ++i)
			for (int c = 0; c < 4; ++c)
				out.rgba[i * 4 + c] = c == 3 || src.surface[i] == render::LitImage::None ? sky[c]
				                                                                          : static_cast<uint8_t>(std::pow(std::clamp(src.rgb[i][c] * 1.6f, 0.0f, 1.0f), 1 / 2.2f) * 255 + 0.5f);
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
	const lod::TreeBakeConfig cfg = treeBakeConfig(a, assets);
	lod::TreeImpostorCache cache(assets, *gpu, a.cache, cfg, pbr.get());
	const auto views = viewsAround();
	// A name per run: two checks at once must not read each other's cards.
	const std::string stem = std::format("lodlite_treecheck_{:x}", std::chrono::steady_clock::now().time_since_epoch().count());
	const fs::path sheet = fs::temp_directory_path() / (stem + ".dds");

	std::string report = "model\tnear side\tlow\thigh\tnear above\tfar side\tlow\thigh\tfar above\tnear cards\tfar cards\tcard Mpx"
						 "\tnear light overcast\tsun in front\tbeside\tbehind\tfar light overcast\tsun in front\tbeside\tbehind\tnear look\tworst\tfar look\tworst\n";
	std::vector<double> nearLook, nearWorst, farLook, nearSide, farSide, overcast, front, side, back, farSunny;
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
		const std::vector<uint8_t> sheetBytes = readFile(sheet), sheetNormals = readFile(fs::temp_directory_path() / (stem + "_n.dds"));
		render::ViewBaker baker(*gpu, [&](const std::string& p) -> std::optional<std::vector<uint8_t>> {
			return p == kSheet ? std::optional(sheetBytes) : p == lod::treeAtlasPagePath(kSheet, 0, true) ? std::optional(sheetNormals) : assets.read(p);
		});

		std::array<render::Vec3, 2> box{render::Vec3{1e30f, 1e30f, 1e30f}, render::Vec3{-1e30f, -1e30f, -1e30f}};
		for (auto& m : *meshes)
			for (auto& t : m.triangles)
				for (uint32_t i : t)
					for (int c = 0; c < 3; ++c)
						box[0][c] = std::min(box[0][c], m.positions[i][c]), box[1][c] = std::max(box[1][c], m.positions[i][c]);
		auto draw = [&](const std::vector<nif::Mesh>& what, uint32_t size) {
			render::BakeSettings s;
			s.maxSize = size;
			s.pbrAlbedoGamma = cfg.image.pbrAlbedoGamma;
			s.bounds = box;
			return baker.bake(what, views, s);
		};
		const auto nearMeshes = cardMeshes(cache, atlas, model, lod::TreeDetail::Near), farMeshes = cardMeshes(cache, atlas, model, lod::TreeDetail::Far);
		// About the size on screen where each level takes over.
		const Cover nearCover = compare(draw(*meshes, 192), draw(nearMeshes, 192)), farCover = compare(draw(*meshes, 64), draw(farMeshes, 64));
		auto measure = [&](const std::vector<nif::Mesh>& what, uint32_t size, render::ShadedAs as) { return lod::measureLight(baker, what, {size, as, box, cfg.pbrVertexOcclusion}); };
		const Light nearLight = compareLight(measure(*meshes, 192, render::ShadedAs::FullModel), measure(nearMeshes, 192, render::ShadedAs::ObjectLod));
		const Light farLight = compareLight(measure(*meshes, 64, render::ShadedAs::FullModel), measure(farMeshes, 64, render::ShadedAs::ObjectLod));
		overcast.push_back(nearLight.overcast), front.push_back(nearLight.front), side.push_back(nearLight.side), back.push_back(nearLight.back);
		farSunny.push_back(farLight.sunny());
		nearSide.push_back(nearCover.side);
		farSide.push_back(farCover.side);
		// Low sun from the front, beside and behind, all around the tree.
		const std::vector<render::View> around(views.begin(), views.begin() + kYaws);
		const std::vector<render::GameLight> lowSun(lod::treeLights().begin() + 1, lod::treeLights().begin() + 4);
		auto look = [&](const std::vector<nif::Mesh>& cards, uint32_t size) {
			const auto real = baker.shade(*meshes, around, lowSun, {size, render::ShadedAs::FullModel, box, cfg.pbrVertexOcclusion});
			const auto lod = baker.shade(cards, around, lowSun, {size, render::ShadedAs::ObjectLod, box, cfg.pbrVertexOcclusion});
			double mean = 0, worst = 0;
			for (size_t v = 0; v < around.size(); ++v)
				for (size_t l = 0; l < lowSun.size(); ++l) {
					const double e = lookError(real[v][l], lod[v][l]);
					mean += e / (around.size() * lowSun.size());
					worst = std::max(worst, e);
				}
			return std::pair{mean, worst};
		};
		const auto [nearMean, nearMax] = look(nearMeshes, 192);
		const auto [farMean, farMax] = look(farMeshes, 64);
		nearLook.push_back(nearMean), nearWorst.push_back(nearMax), farLook.push_back(farMean);
		size_t pixels = 0;
		for (auto& c : imp->cards)
			pixels += c.image.color.rgba.size() / 4;
		std::format_to(std::back_inserter(report), "{}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{}\t{}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.2f}\t{:.3f}\t{:.3f}\t{:.3f}\t{:.3f}\n", model, nearCover.side,
			nearCover.sideLow, nearCover.sideHigh, nearCover.above, farCover.side, farCover.sideLow, farCover.sideHigh, farCover.above, imp->nearCount,
			imp->cards.size() - imp->nearCount, pixels / 1e6, nearLight.overcast, nearLight.front, nearLight.side, nearLight.back,
			farLight.overcast, farLight.front, farLight.side, farLight.back, nearMean, nearMax, farMean, farMax);

		if (!a.target.empty() && !a.out.empty()) {
			const std::vector<render::View> shown{views[0], views[1], views[2], views[3], views[kYaws + 1]};
			auto lit = [&](const std::vector<nif::Mesh>& what, render::ShadedAs as) { return baker.shade(what, shown, lod::treeLights(), {384, as, box, cfg.pbrVertexOcclusion}); };
			const auto full = lit(*meshes, render::ShadedAs::FullModel), nearCards = lit(nearMeshes, render::ShadedAs::ObjectLod), farCards = lit(farMeshes, render::ShadedAs::ObjectLod);
			for (size_t view = 0; view < shown.size(); ++view)
				for (auto [name, light] : {std::pair{"overcast", 0}, {"front", 1}, {"beside", 2}, {"behind", 3}}) {
					std::vector<render::Image> row;
					for (auto* set : {&full, &nearCards, &farCards})
						row.push_back(overSky((*set)[view][light]));
					render::savePng(render::hstack({&row[0], &row[1], &row[2]}), a.out / std::format("{}_{}_{}.png", fs::path(model).stem().string(), view, name));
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
	std::println("Brightness against the model, near, overcast: {}; sun behind the viewer: {}; beside: {}; behind the tree: {}; far, sunny: {}", summary(overcast), summary(front),
		summary(side), summary(back), summary(farSunny));
	auto fine = [](std::vector<double> v) {
		std::ranges::sort(v);
		return v.empty() ? std::string("none") : std::format("median {:.3f}, 95% {:.3f}, max {:.3f}", v[v.size() / 2], v[v.size() * 19 / 20], v.back());
	};
	std::println("Look error against the model (0 is right), near: {}; from the worst side: {}; far: {}", fine(nearLook), fine(nearWorst), fine(farLook));
	return 0;
}

}
