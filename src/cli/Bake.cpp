#include "Cli.h"

#include "Gpu.h"
#include "ImageIo.h"
#include "ImageOps.h"
#include "Nif.h"
#include "TreeImpostors.h"
#include "ViewBaker.h"
#include "WorldLod.h"
#include "vfs/Mo2Assets.h"
#include "vfs/Mo2Instance.h"

#include <chrono>
#include <print>

namespace lodlite::cli {

// Bakes one tree model's cards; writes PNG strips and a BC7 DDS.
int bake(const Args& a)
{
	auto mo2 = openInputs(a);
	const auto names = pluginNames(mo2.plugins());
	vfs::Mo2Assets assets(mo2, names);
	std::string path = vfs::normalizePath(a.target);
	if (!path.starts_with("meshes\\"))
		path = "meshes\\" + path;
	auto bytes = assets.read(path);
	if (!bytes) {
		std::println("{} not found", path);
		return 1;
	}
	auto meshes = nif::readMeshes(*bytes);
	if (!meshes) {
		std::println("{}: cannot parse", path);
		return 1;
	}
	std::println("{} from {}: {} shapes", path, assets.origin(path), meshes->size());
	for (auto& m : *meshes)
		std::println("  {} verts={} tris={} diffuse={} normal={} alpha={} flags=0x{:04X} ref={} f1=0x{:08X} f2=0x{:08X} colors={}", m.name,
			m.positions.size(), m.triangles.size(), m.material.textures[0], m.material.textures[1], m.material.hasAlpha,
			m.material.alphaFlags, m.material.alphaThreshold, m.material.flags1, m.material.flags2, !m.colors.empty());

	auto gpu = render::Gpu::create();
	std::println("GPU: {}", gpu->adapterName());
	render::ViewBaker baker(*gpu, [&](const std::string& p) { return assets.read(p); });
	lod::TreeBakeConfig cfg = treeBakeConfig(a, assets);  // as the world build bakes trees
	if (a.views > 0)
		cfg.nearCards.leafCards = a.views;
	const auto t0 = std::chrono::steady_clock::now();
	lod::TreeImpostor tree;
	lod::bakeTreeCards(tree, baker, *meshes, cfg);
	std::println("baked {} near + {} far cards in {:.2f} s", tree.nearCount, tree.cards.size() - tree.nearCount, secondsSince(t0));
	for (auto& t : baker.missingTextures())
		std::println("  missing texture {}", t);
	std::vector<const render::Image*> colors, normals;
	for (auto& card : tree.cards) {
		const auto& b = card.image;
		std::println("  view dir=({:.2f},{:.2f},{:.2f}) {}x{} rect x[{:.0f},{:.0f}] y[{:.0f},{:.0f}] offset {:.0f}", b.view.dir[0], b.view.dir[1],
			b.view.dir[2], b.color.width, b.color.height, b.rect.left, b.rect.right, b.rect.bottom, b.rect.top, card.offset);
		colors.push_back(&b.color);
		normals.push_back(&b.normal);
	}
	const std::string stem = fs::path(path).stem().string();
	const auto colorStrip = render::hstack(colors), normalStrip = render::hstack(normals);
	render::savePng(colorStrip, a.out / (stem + "_color.png"));
	render::savePng(normalStrip, a.out / (stem + "_normal.png"));
	render::saveDds(colorStrip, a.out / (stem + "_color.dds"), {render::DdsFormat::BC7, 0.5f, true}, gpu.get());
	std::println("wrote {}", (a.out / (stem + "_*")).string());
	return 0;
}

}
