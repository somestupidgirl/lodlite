#include "WorldInputs.h"

#include "LodOutput.h"

#include <algorithm>
#include <print>

namespace lodlite::cli {

WorldInputs::WorldInputs(const Args& a, bool toWrite)
	: mo2(toWrite ? openToWrite(a) : openInputs(a)), files(mo2.plugins(&problems)), lo(lod::loadInputOrder(files, &problems)), model(world::build(lo, &stats))
{
	world = model.findWorld(a.world, &worldId);
	if (const auto name = addTerrainOnlyPlugin(lo, mo2, &problems); !name.empty())
		std::println("terrain only (not active in game): {}", name);
}

std::string addTerrainOnlyPlugin(esp::LoadOrder& lo, const vfs::Mo2Instance& mo2, std::vector<std::string>* problems)
{
	const auto plugin = mo2.terrainOnlyPlugin();
	if (!plugin)
		return {};
	size_t position = 0;  // after the last official master loaded
	for (auto name : vfs::Mo2Instance::implicitPlugins())
		if (const int i = lo.find(name); i >= 0)
			position = std::max(position, static_cast<size_t>(i) + 1);
	return lo.addTerrainOnly(plugin->first, plugin->second, position, problems) ? plugin->first : std::string{};
}

bool hasWorld(const WorldInputs& in, const Args& a)
{
	if (!in.world)
		std::println("worldspace {} not found", a.world);
	return in.world != nullptr;
}

std::unique_ptr<WorldInputs> openWorld(const Args& a, bool toWrite)
{
	auto in = std::make_unique<WorldInputs>(a, toWrite);
	return hasWorld(*in, a) ? std::move(in) : nullptr;
}

WorldAssets::WorldAssets(const WorldInputs& in, const Args& a)
	: assets(in.mo2, pluginNames(in.files)), lodModels(lod::LodModelIndex::build(assets, a.lodPickFit))
{
}

WorldRefs::WorldRefs(const WorldInputs& in, const WorldAssets& wa, int level)
	: req{&in.model, in.world, lod::mergedChildren(in.model, in.worldId), &wa.lodModels, &wa.assets, level, 0, 0}, refs(lod::worldRefs(in.world, req.merged)),
	  twins(in.model, in.world, refs)
{
}

}
