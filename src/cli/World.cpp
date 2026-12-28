#include "Cli.h"
#include "BosSwaps.h"
#include "ObjectChunk.h"
#include "PluginKey.h"
#include "util/Text.h"
#include "util/Parallel.h"
#include "util/Hash.h"

#include "LodOutput.h"
#include "Gpu.h"
#include "ImageIo.h"
#include "Nif.h"
#include "TexGenRules.h"
#include "TreeImpostors.h"
#include "PbrPatcher.h"
#include "PointIndex.h"
#include "Seasons.h"
#include "StandIns.h"
#include "WorldLod.h"
#include "WorldSelection.h"
#include "esp/LoadOrder.h"
#include "vfs/Mo2Assets.h"
#include "vfs/Mo2Instance.h"
#include "vfs/TrackingAssetSource.h"
#include "world/Builder.h"
#include "TerrainLod.h"
#include "world/Terrain.h"
#include "world/TerrainLayers.h"
#include "WorldInputs.h"
#include "util/Hash.h"

#include <chrono>
#include <map>
#include <ostream>
#include <print>
#include <ranges>
#include <set>
#include <tuple>

namespace lodlite::cli {

namespace {

	using lod::PointIndex;

	// Chunk files (level, x, y) of a world in an objects folder.
	std::set<std::tuple<int, int, int>> chunkFiles(const fs::path& dir, const std::string& world)
	{
		std::set<std::tuple<int, int, int>> r;
		for (const auto& [c, path] : lod::objectChunkFiles(dir, world))
			if (c.level >= 0)
				r.insert({c.level, c.x, c.y});
		return r;
	}

	// Chunk coverage and vertex overlap of our objects folder against another generator's (--compare).
	// --report: per chunk, the share of their vertices within 8 units of ours, and of ours within 8 of theirs.
	void compareChunks(const Args& a, const std::string& world, const fs::path& ourDir, const fs::path& theirDir, const fs::path& report)
	{
		const auto ours = chunkFiles(ourDir, world), theirs = chunkFiles(theirDir, world);
		for (int level : a.levels) {
			size_t o = 0, t = 0, both = 0;
			for (auto& c : ours) o += std::get<0>(c) == level;
			for (auto& c : theirs)
				if (std::get<0>(c) == level) {
					++t;
					both += ours.contains(c);
				}
			std::println("compare level {:2}: ours {}, theirs {}, both {}, only theirs {}", level, o, t, both, t - both);
		}
		if (report.empty())
			return;
		// Per chunk: share of their vertices within 8 units of ours, and of ours within 8 of theirs.
		std::vector<std::tuple<int, int, int>> all(theirs.begin(), theirs.end());
		for (auto& c : ours)
			if (!theirs.contains(c))
				all.push_back(c);
		struct Row {
			size_t ourVerts = 0, theirVerts = 0;
			double theirsCovered = 0, oursMatched = 0;
		};
		std::vector<Row> rows(all.size());
		parallelFor(all.size(), 0, [&](size_t n) {
			auto [l, x, y] = all[n];
			const auto name = lod::chunkFileName(world, l, x, y);
			auto read = [&](const fs::path& dir) {
				std::vector<std::array<float, 3>> pts;
				std::error_code ec;
				if (!fs::exists(dir / name, ec))
					return pts;
				if (auto m = nif::readMeshes(readFile(dir / name)))
					for (auto& s : *m)
						pts.insert(pts.end(), s.positions.begin(), s.positions.end());
				return pts;
			};
			const auto op = read(ourDir), tp = read(theirDir);
			auto& r = rows[n];
			r.ourVerts = op.size();
			r.theirVerts = tp.size();
			if (!op.empty() && !tp.empty()) {
				r.theirsCovered = PointIndex(op).matched(tp, 8.0f, 4000);
				r.oursMatched = PointIndex(tp).matched(op, 8.0f, 4000);
			}
		});
		auto f = createFile(report);
		std::println(f, "level\tx\ty\tour verts\ttheir verts\ttheirs covered %\tours matched %");
		for (size_t n = 0; n < all.size(); ++n) {
			auto [l, x, y] = all[n];
			std::println(f, "{}\t{}\t{}\t{}\t{}\t{:.0f}\t{:.0f}", l, x, y, rows[n].ourVerts, rows[n].theirVerts, rows[n].theirsCovered * 100, rows[n].oursMatched * 100);
		}
		finishFile(f, report);
		std::println("report {}", pathU8(report));
	}

	// One `world` run. What every world shares (plugins, file index, TexGen rules, settings) is
	// read once; the parts only a build needs (load order, world model, LOD model index, GPU, tree
	// impostors) are made when the first world is not up to date, so a run with nothing changed
	// parses no plugin.
	class WorldLodRun {
	public:
		explicit WorldLodRun(const Args& a_args) :
			a(a_args), mo2(openToWrite(a)), files(mo2.plugins(&problems)), names(pluginNames(files)), tPlugins(secondsSince(t0)),
			assets(mo2, names), tIndex(secondsSince(t0)), texGen(loadTexGen(a, mo2, assets, names)), pbr(lod::PbrPatcher::forPGLite(assets)), bake(treeBakeConfig(a, assets)),
			seasons(lod::readSeasonsConfig(assets, a.seasons))
		{
			if (a.hasLevels) {
				cfg.levels = a.levels;
				if (a.mapLod32 && !std::ranges::contains(cfg.levels, 32))
					cfg.levels.push_back(32);
			} else {
				cfg.levels = a.mapLod32 ? std::vector<int>{4, 8, 16, 32} : std::vector<int>{4, 8, 16};
				if (!a.mapLod32)
					cfg.pruneLevels = {32};
			}
			cfg.threads = a.threads;
			cfg.atlas.enabled = a.atlas;
			cfg.largeRefs = a.largeRefs;
			cfg.autoLod.enabled = a.autoLod;
			cfg.lodPickFit = a.lodPickFit;
			cfg.ultraTreeLevels = a.ultraTrees;
			cfg.treeBrightness = {a.crownBrightness, a.trunkBrightness, a.flatTrunkBrightness};
			terrainCfg.threads = a.threads;
			terrainCfg.bake.vertexColorStrength = a.terrainVertexColors ? 1.0f : 0.0f;
			terrainCfg.defaultDiffuse = mo2.iniSetting("Landscape", "sDefaultLandDiffuseTexture");
			terrainCfg.defaultNormal = mo2.iniSetting("Landscape", "sDefaultLandNormalTexture");
			pluginKey = lod::pluginLodKeyWithCache(assets, files, a.out);
			bosKey = lod::bosSwapsKeyWithCache(assets, a.out);
			if (pluginKey.cacheStale)
				lod::savePluginHashes(a.out, pluginKey);
			if (bosKey.cacheStale)
				lod::saveBosHashes(a.out, bosKey.files);
			pbrTone = lod::detectPbrLodTone(assets);
			sharedOutputsReason = lod::sharedOutputsMissingReason(a.out, &assets, &pbrTone);
			sharedKeyParts = lod::worldLodSharedKeyParts(assets, names, cfg,
				{a.trees ? &bake : nullptr, a.clip, texGen ? &*texGen : nullptr, true, pbr.get(), a.terrainTiles ? &terrainCfg : nullptr, bosKey.key, pluginKey.key});
			if (const uint64_t sk = lod::seasonsKey(seasons, assets))  // only with seasons built: other setups keep their keys
				sharedKeyParts.options = Fnv{}.add(sharedKeyParts.options).add(sk).h;
			sharedKey = lod::worldLodSharedKey(sharedKeyParts);
			printSeasons();
			if (pbr)
				std::println("PGLite TruePBR: on ({} configs in PBRNifPatcher)", pbr->configFiles());
			std::println("inputs: {} plugins, {} loose files in {} folders, {} archives ({:.1f} s: plugins {:.1f}, file index {:.1f}, TexGen rules {:.1f})", names.size(),
				assets.looseCount(), mo2.searchOrder().size(), assets.archiveCount(), secondsSince(t0), tPlugins, tIndex - tPlugins, secondsSince(t0) - tIndex);
			// An inactive terrain LOD generation plugin (SSE-Terrain-Tamriel) feeds terrain alone (addTerrainOnlyPlugin).
			if (const auto t = mo2.terrainOnlyPlugin()) {
				sharedKey = Fnv{}.add(sharedKey).str(vfs::normalizePath(t->first)).add(assets.stamp(t->first)).h;
				std::println("terrain only (not active in game): {}", t->first);
			}
		}

		// --world all: every world with a LODSettings file and its own LOD (lod/WorldSelection);
		// otherwise the comma-separated editor IDs given.
		std::vector<std::string> worlds()
		{
			if (a.world != "all") {
				auto list = worldList(a);
				if (!a.excludeWorlds.empty()) {
					std::erase_if(list, [&](const std::string& w) {
						if (!std::ranges::contains(a.excludeWorlds, lower(w)))
							return false;
						std::println("  not built: {}: excluded by user setting", w);
						return true;
					});
				}
				noteUnbuiltSeasonWorlds(list);
				return list;
			}
			const uint64_t key = lod::lodWorldsKey(assets, names, pluginKey.key, a.excludeWorlds);
			auto sel = a.force ? std::nullopt : lod::cachedLodWorlds(a.out, key);
			if (sel && sel->empty())
				sel.reset();  // never stay stuck on a cached 0-world result; re-check and print skip reasons
			const bool cached = sel.has_value();
			if (!cached) {
				const auto found = lod::lodWorlds(parts().model, assets, a.excludeWorlds);
				for (auto& s : found.skipped)
					std::println("  not built: {}", s);
				for (auto& s : found.notes)
					std::println("  {}", s);
				// Worlds of the last run that are not in the list any more: their output goes, so the engine draws their own LOD again.
				for (auto& w : lod::previousLodWorlds(a.out))
					if (!std::ranges::contains(found.worlds, w)) {
						removedAny_ = true;
						std::println("  {}: no longer built, {} files of its output deleted", w, lod::removeWorldLod(a.out, w));
					}
				const uint64_t finalKey = lod::lodWorldsKey(assets, names, pluginKey.key, a.excludeWorlds);
				lod::saveLodWorlds(a.out, finalKey, found.worlds);
				sel = found.worlds;
			}
			std::string list;
			for (auto& w : *sel)
				list += (list.empty() ? "" : ", ") + w;
			std::println("worlds with LOD{}: {}: {}", cached ? " (same plugins and LODSettings as the last run)" : "", sel->size(), list);
			lastWorlds_ = *sel;
			noteUnbuiltSeasonWorlds(*sel);
			return *sel;
		}

		lod::WorldLodKeyParts keyPartsForWorld(std::string_view world) const
		{
			auto p = sharedKeyParts;
			p.plugins = pluginKey.keyForWorld(world);
			return p;
		}

		std::vector<std::string> checkReasons(const std::vector<std::string>& list) const
		{
			std::vector<std::string> reasons(list.size());
			if (a.force || !a.compare.empty()) {
				std::ranges::fill(reasons, a.force ? std::string("forced") : std::string("compare"));
				return reasons;
			}
			parallelFor(list.size(), cfg.threads, [&](size_t i) {
				const auto wp = keyPartsForWorld(list[i]);
				const uint64_t wk = lod::worldLodInputsKey(lod::worldLodSharedKey(wp), list[i]);
				const auto& ch = pluginKey.changedForWorld(list[i]);
				std::vector<lod::SeasonOutputs> seasonOutputs;
				for (const auto* s : seasons.forWorld(list[i]))
					seasonOutputs.push_back({s->suffix, s->objectLod, s->terrainLod && a.terrainTiles});
				lod::WorldRebuildCheck check{&wp, &assets, pbr.get(), &bosKey.changedFiles, &ch, &sharedOutputsReason};
				check.seasons = &seasonOutputs;
				reasons[i] = lod::worldLodRebuildReason(a.out, list[i], wk, cfg.largeRefs, check);
			});
			return reasons;
		}

		// 0: built or up to date; 1: no such world.
		int build(const std::string& world, bool severalWorlds, const std::string& reason)
		{
			const auto tw = std::chrono::steady_clock::now();
			if (reason.empty()) {
				std::println("{}: up to date, same inputs as the last build (--force 1 builds anyway); {:.1f} s", world, secondsSince(tw));
				return 0;
			}
			builtAny_ = true;
			auto& p = parts();
			const auto worldParts = keyPartsForWorld(world);
			const uint64_t inputsKey = lod::worldLodInputsKey(lod::worldLodSharedKey(worldParts), world);
			uint32_t worldId = 0;
			if (!p.model.findWorld(world, &worldId)) {
				std::println("worldspace {} not found", world);
				return 1;
			}
			std::println("--- {} ({})", world, reason);
			const auto settings = lod::readLodSettings(assets, world);
			if (settings)
				std::println("LOD tree: south-west cell {},{}, {} cells across, levels {}-{}", settings->swX, settings->swY, settings->stride, settings->minLevel, settings->maxLevel);
			else
				std::println("no {}: the engine draws no LOD for this world; chunks on the grid from cell 0,0", lod::lodSettingsPath(world));
			const auto tt = std::chrono::steady_clock::now();
			const auto terrain = world::Terrain::build(p.lo, worldId);
			std::println("terrain: {} cells with heights ({:.1f} s)", terrain.cells(), secondsSince(tt));
			vfs::TrackingAssetSource tracker(assets);
			lod::WorldLodInputs in{&p.model, worldId, &p.lodModels, &tracker, p.impostors ? &*p.impostors : nullptr, p.gpu.get(), a.out};
			if (a.clip)
				in.terrain = &terrain;
			in.texGen = texGen ? &*texGen : nullptr;
			in.pbr = pbr.get();
			in.pbrTone = pbrTone;
			in.dynamicModels = &p.dynamicModels;
			in.settings = settings.value_or(lod::LodSettings{});
			auto st = lod::buildWorldLod(in, cfg, [](const std::string& s) { std::println("{}", s); });

			if (p.impostors) {
				if (st.atlasPages > 1)
					std::println("tree LOD: {} models; atlas {} models, {} pages (up to {}x{}){} ({:.1f} s)", st.treeModels, st.atlasModels, st.atlasPages,
						st.atlasWidth, st.atlasHeight, st.atlasWritten ? ", written" : ", unchanged", st.treeSeconds);
				else
					std::println("tree LOD: {} models; atlas {} models, {}x{}{} ({:.1f} s)", st.treeModels, st.atlasModels, st.atlasWidth, st.atlasHeight,
						st.atlasWritten ? ", written" : ", unchanged", st.treeSeconds);
			}
		for (auto& [level, ls] : st.levels)
			std::println("level {:2}: {} chunks: {} built, {} unchanged, {} empty, {} removed; built: {} refs, {} trees, {} vertices, {} triangles ({} under ground or water clipped)", level,
				ls.chunks, ls.built, ls.unchanged, ls.empty, ls.removed, ls.refs, ls.trees, ls.vertices, ls.triangles, ls.clippedTriangles);
		size_t missing = 0;
		for (auto& [m, n] : st.missingModels)
			missing += n;
		if (missing)
			std::println("{} refs whose LOD model file is missing ({} files), e.g. {}", missing, st.missingModels.size(), st.missingModels.begin()->first);
		size_t missingTextures = 0;
		for (auto& [t, n] : st.missingTextures)
			missingTextures += n;
		if (missingTextures)
			std::println("{} shapes of the chunks built name a texture no mod or archive has ({} files), e.g. {}", missingTextures, st.missingTextures.size(), st.missingTextures.begin()->first);
		if (st.flatNormalShapes)
			std::println("{} shapes of the chunks built name no normal map: given {}", st.flatNormalShapes, lod::kFlatNormalTexture);
		std::println("PBR albedo LOD copies: {} written, {} unchanged, {} failed ({:.1f} s){}", st.pbrTextures.written, st.pbrTextures.unchanged,
			st.pbrTextures.failed, st.textureSeconds, st.pbrTextures.failedPaths.empty() ? "" : ", e.g. " + st.pbrTextures.failedPaths.front());
		if (texGen)
			std::println("stitched LOD textures: {} written, {} unchanged, {} failed{}", st.texGenTextures.written, st.texGenTextures.unchanged,
				st.texGenTextures.failed,
				st.texGenTextures.failedPaths.empty() ? "" : ", e.g. " + st.texGenTextures.failedPaths.front());
		std::println("tiling LOD textures (<= {}px): {} written ({} mip-sliced, {} re-encoded), {} unchanged, {} failed{}",
			lod::kMaxTilingLodTextureSize, st.tilingTextures.written, st.tilingTextures.sliced, st.tilingTextures.reencoded,
			st.tilingTextures.unchanged, st.tilingTextures.failed,
			st.tilingTextures.failedPaths.empty() ? "" : ", e.g. " + st.tilingTextures.failedPaths.front());
		if (st.opaqueTilingTextures.written || st.opaqueTilingTextures.unchanged || st.opaqueTilingTextures.failed)
			std::println("opaque tiling LOD diffuses (alpha stripped, <= {}px): {} written, {} unchanged, {} failed{}",
				lod::kMaxTilingLodTextureSize, st.opaqueTilingTextures.written, st.opaqueTilingTextures.unchanged,
				st.opaqueTilingTextures.failed,
				st.opaqueTilingTextures.failedPaths.empty() ? "" : ", e.g. " + st.opaqueTilingTextures.failedPaths.front());
		{
			const auto& oa = st.objectAtlas;
			std::println("object atlas: {} texture sets in {} pages ({:.0f}% of their area used); {} added, {} moved, {} repainted, {} freed, {} unreadable{}; {} pages written, {} removed ({:.1f} s)",
				oa.slots, oa.pages, oa.pages ? 100.0 * double(oa.usedPixels) / (double(oa.pages) * cfg.atlas.page * cfg.atlas.page) : 0.0, oa.added, oa.moved, oa.repainted, oa.freed,
				oa.unavailable, oa.unavailablePaths.empty() ? "" : " (e.g. " + oa.unavailablePaths.front() + ")", oa.pagesWritten, oa.pagesRemoved, st.atlasSeconds);
		}
		std::println("{}: chunks {:.1f} s on {} threads; buildWorldLod {:.1f} s; run total {:.1f} s", world, st.chunkSeconds, st.threads, st.totalSeconds,
			secondsSince(t0));

			std::optional<world::TerrainLayers> layers;
			buildTerrain(world, worldId, terrain, settings, tracker, layers);
			buildSeasons(world, worldId, in, terrain, settings, layers);
			lod::writeWorldLodDeps(a.out, world, tracker.snapshot(), cfg.levels.size() < 3, pbr.get());
			lod::markWorldLodCurrent(a.out, world, inputsKey, &worldParts);  // every output written: the next run with these inputs has nothing to do
			std::println("stand-ins: {} models written this run, {} cells in {} ({}){}", st.standInCells, st.standInListCells, lod::standInListPath(world),
				st.standInListWritten ? "written" : "unchanged", st.standInPluginRemoved ? "; lodlite.esp of an older build deleted (the SKSE plugin attaches them now)" : "");
			if (cfg.largeRefs == lod::LargeRefMode::Ring)
				std::println("mid ring: {} refs in {} cells, {} ({}){}", st.ring.refs, st.ring.cells, lod::ringListPath(world), st.ring.written ? "written" : "unchanged",
					st.ring.unnamed ? std::format("; {} refs left out (plugin without a name)", st.ring.unnamed) : "");
			else
				std::println("large refs: the engine's{}", st.ringListRemoved ? "; ring list of an earlier build deleted" : "");
			std::println("dynamic LOD: {} entries ({} switchable, {} animated/effect, {} night glow; {} excluded from static), {} ({}){}",
				st.dynamic.total, st.dynamic.switchable, st.dynamic.animated, st.dynamic.nightGlow, st.dynamic.excludedFromStatic,
				lod::dynamicListPath(world), st.dynamic.written ? "written" : "unchanged",
				st.dynamic.unnamed ? std::format("; {} refs left out (plugin without a name)", st.dynamic.unnamed) : "");
			if (st.occlusion.cells)
				std::println("occlusion: {} cells, {} ({}{}, {:.2f} s)", st.occlusion.cells, lod::tvdtFilePath(world),
					st.occlusion.written ? "written" : "unchanged",
					st.occlusion.written ? std::format(", avg {:.1f}% blocks visible", st.occlusion.avgVisiblePct) : "",
					st.occlusion.seconds);

			if (!a.compare.empty()) {
				// --compare: the other generator's objects folder, or its Data folder (several worlds)
				std::error_code ec;
				const fs::path theirs = fs::exists(a.compare / "meshes", ec) ? a.compare / "meshes" / "terrain" / vfs::normalizePath(world) / "objects" : a.compare;
				fs::path report = a.report;
				if (!report.empty() && severalWorlds)
					report.replace_filename(u8path(std::format("{}.{}{}", pathU8(report.stem()), world, pathU8(report.extension()))));
				compareChunks(a, world, a.out / "meshes" / "terrain" / vfs::normalizePath(world) / "objects", theirs, report);
			}
			return 0;
		}

		// Terrain LOD (--terrain-tiles, default on) for a world the engine draws LOD for; off: an
		// earlier build's files go, so the installed terrain LOD shows again.
		void buildTerrain(const std::string& world, uint32_t worldId, const world::Terrain& terrain, const std::optional<lod::LodSettings>& settings,
			const vfs::AssetSource& terrainAssets, std::optional<world::TerrainLayers>& layersOut)
		{
			if (!a.terrainTiles || !settings) {
				if (const size_t n = lod::removeTerrainLod(a.out, world))
					std::println("terrain LOD: {} files of an earlier build deleted", n);
				return;
			}
			auto& p = parts();
			const auto tl = std::chrono::steady_clock::now();
			const auto& layers = layersOut.emplace(world::TerrainLayers::build(p.lo, worldId));
			const double layerSeconds = secondsSince(tl);
			const auto st = lod::buildTerrainLod({terrain, layers, p.model, terrainAssets, *settings, world}, a.out, terrainCfg);
			for (const auto& [level, ls] : st.levels)
				std::println("terrain level {:2}: {} tiles: {} built, {} unchanged, {} removed; built: {} vertices", level, ls.nodes, ls.built, ls.unchanged, ls.removed, ls.vertices);
			std::println("terrain LOD: {:.1f} s (layers {:.1f} s); {} texture levels decoded, {} landscape texture files unreadable; pixels built from LAND {}, installed tiles {}, default texture {}", layerSeconds + st.seconds, layerSeconds,
				st.decodes, st.unreadable, st.bake.landPixels, st.bake.installedPixels, st.bake.defaultPixels);
		}

		// Seasons of Skyrim (lod/Seasons): each season the world is listed in, after its default
		// build (whose terrain files the seasonal terrain links to): object LOD with the season's base
		// swaps in the model (put back after), terrain LOD with its land texture swaps. A season no
		// longer built for the world loses its files.
		void buildSeasons(const std::string& world, uint32_t worldId, const lod::WorldLodInputs& base, const world::Terrain& terrain,
			const std::optional<lod::LodSettings>& settings, std::optional<world::TerrainLayers>& layers)
		{
			const auto list = seasons.forWorld(world);
			for (const std::string_view suffix : lod::kSeasonSuffixes) {
				const auto it = std::ranges::find_if(list, [&](const lod::SeasonConfig* s) { return s->suffix == suffix; });
				const lod::SeasonConfig* s = it == list.end() ? nullptr : *it;
				const bool objects = s && s->objectLod;
				const bool terrainOn = s && s->terrainLod && a.terrainTiles && settings;
				if (!objects || !terrainOn)
					if (const size_t n = lod::removeSeasonLod(a.out, world, suffix, !objects, !terrainOn))
						std::println("season {}: {} files of an earlier build deleted (not built for {} now)", suffix, n, world);
				if (!s)
					continue;
				auto& p = parts();
				const lod::SeasonSwaps& sw = swapsOf(*s);
				if (objects) {
					std::vector<uint32_t> worldIds{worldId};
					for (const auto& child : lod::mergedChildren(p.model, worldId))
						for (const auto& [id, w] : p.model.worlds)
							if (&w == child.world)
								worldIds.push_back(id);
					struct Undo {
						lod::SeasonSwapUndo list;
						~Undo() { lod::undoSeasonSwaps(list); }
					} undo{lod::applySeasonSwaps(p.model, worldIds, *s, sw)};
					lod::WorldLodInputs in = base;
					in.season = s->suffix;
					const auto st = lod::buildWorldLod(in, cfg, [](const std::string& line) { std::println("{}", line); });
					size_t built = 0, unchanged = 0, removed = 0;
					for (const auto& [level, ls] : st.levels) {
						built += ls.built;
						unchanged += ls.unchanged;
						removed += ls.removed;
					}
					std::println("season {} objects: {} refs swapped; chunks {} built, {} unchanged, {} removed; object atlas {} pages ({} written); {:.1f} s",
						s->suffix, undo.list.size(), built, unchanged, removed, st.objectAtlas.pages, st.objectAtlas.pagesWritten, st.totalSeconds);
				}
				if (terrainOn) {
					if (!layers)
						layers.emplace(world::TerrainLayers::build(p.lo, worldId));
					size_t cells = 0;
					const auto swapped = layers->withTextureSwaps(sw.landTextures, &cells);
					const auto st = lod::buildTerrainLod({terrain, swapped, p.model, *base.assets, *settings, world, s->suffix}, a.out, terrainCfg);
					size_t built = 0, linked = 0, unchanged = 0, removed = 0;
					for (const auto& [level, ls] : st.levels) {
						built += ls.built;
						linked += ls.linked;
						unchanged += ls.unchanged;
						removed += ls.removed;
					}
					std::println("season {} terrain: {} cells with swapped land textures; tiles {} built, {} linked to the default, {} unchanged, {} removed; installed tiles {} copied, {} unchanged; {:.1f} s",
						s->suffix, cells, built, linked, unchanged, removed, st.installedCopies, st.installedKept, st.seconds);
				}
			}
		}

		// A season's swaps, resolved once per run.
		const lod::SeasonSwaps& swapsOf(const lod::SeasonConfig& s)
		{
			if (const auto it = swaps.find(s.suffix); it != swaps.end())
				return it->second;
			auto& p = parts();
			const auto& sw = swaps.emplace(s.suffix, lod::resolveSeasonSwaps(s, p.model, p.lo, assets)).first->second;
			std::println("season {} swaps: {} lines; {} base objects, {} land textures; {} not loaded, {} in a section switched off or of another record type",
				s.suffix, sw.lines, sw.bases.size(), sw.landTextures.size(), sw.unresolved, sw.wrongSection);
			return sw;
		}

		void printSeasons() const
		{
			if (!seasons.installed)
				return;
			std::string list;
			for (const auto& s : seasons.seasons)
				list += std::format("{}{} ({} swap files{}{})", list.empty() ? "" : ", ", s.suffix, s.swapFiles.size(), s.objectLod ? "" : ", no objects",
					s.terrainLod ? "" : ", no terrain");
			std::println("Seasons of Skyrim: seasonal LOD for {}", list.empty() ? "no season" : list);
			for (const auto& n : seasons.notes)
				std::println("  {}", n);
			for (const auto& s : seasons.seasons)
				if (!s.appliesTo("Tamriel"))
					std::println("  {}: Tamriel is not in its Worldspaces: Seasons of Skyrim switches seasonal LOD on by Tamriel's files, so no world shows {} LOD", s.suffix, s.suffix);
		}

		// Worlds a season lists that this run does not build: Seasons of Skyrim asks for their LOD by
		// seasonal names, which only another tool's output can provide.
		void noteUnbuiltSeasonWorlds(const std::vector<std::string>& built) const
		{
			for (const auto& s : seasons.seasons)
				for (const auto& w : s.worlds)
					if (!std::ranges::any_of(built, [&](const std::string& b) { return iequals(b, w); }) && lod::readLodSettings(assets, w))  // own LOD (city worlds draw their parent's)
						std::println("  season {}: {} is listed in its Worldspaces but not built here: its LOD in that season comes from another tool's seasonal files, or is missing", s.suffix, w);
		}

		// Tree impostor cache totals of the whole run (only when a world was built).
		void printImpostorTotals() const
		{
			if (!parts_ || !parts_->impostors)
				return;
			auto& cs = parts_->impostors->stats();
			std::println("tree impostors: {} baked ({:.1f} s), {} from cache, {} removed by a mod (empty model), {} failed", cs.baked, cs.bakeSeconds, cs.loaded,
				cs.emptyModels.size(), cs.failed);
			for (auto& m : cs.failedModels)
				std::println("  no impostor for {}", m);
		}

		void printLodFitPicks() const
		{
			if (parts_)
				cli::printLodFitPicks(parts_->lodModels);
		}

		double seconds() const { return secondsSince(t0); }
		bool modifiedOutputs() const { return builtAny_ || removedAny_; }

	private:
		struct Parts {
			esp::LoadOrder lo;
			world::BuildStats stats;
			world::WorldModel model;
			lod::BosStats bos;
			lod::LodModelIndex lodModels;
			lod::DynamicModelIndex dynamicModels;
			// The GPU also compresses the PBR LOD texture copies (BC7 on the CPU takes minutes per texture), so it exists even without trees.
			std::unique_ptr<render::Gpu> gpu;
			std::optional<lod::TreeImpostorCache> impostors;

			Parts(const Args& a, const std::vector<std::pair<std::string, fs::path>>& files, std::vector<std::string>* problems, const vfs::AssetSource& assets,
				const lod::TreeBakeConfig& bake, const lod::PbrPatcher* pbr, bool lodPickFit) :
				lo(lod::loadInputOrder(files, problems)), model(world::build(lo, &stats)), bos(lod::applyBosSwaps(model, lo, assets)),
				lodModels(lod::LodModelIndex::build(assets, lodPickFit)),
				dynamicModels(lod::DynamicModelIndex::build(assets)), gpu(render::Gpu::create())
			{
				if (a.trees)
					impostors.emplace(assets, *gpu, a.cache, bake, pbr);
			}
		};


		Parts& parts()
		{
			if (!parts_) {
				parts_ = std::make_unique<Parts>(a, files, &problems, assets, bake, pbr.get(), cfg.lodPickFit);  // cfg: the value the shared key hashed
				lod::LodFormExtras extras;
				for (const auto& s : seasons.seasons) {
					const auto& sw = swapsOf(s);
					extras.baseSwaps.insert(extras.baseSwaps.end(), sw.bases.begin(), sw.bases.end());
					extras.baseKeys.insert(extras.baseKeys.end(), sw.missingBases.begin(), sw.missingBases.end());
					extras.baseEdids.insert(extras.baseEdids.end(), sw.missingBaseEdids.begin(), sw.missingBaseEdids.end());
					extras.landKeys.insert(extras.landKeys.end(), sw.missingLand.begin(), sw.missingLand.end());
				}
				const auto newForms = lod::buildLodForms(parts_->model, &parts_->bos, &extras);
				if (newForms.hash != pluginKey.formsHash) {
					auto prevChanged = std::move(pluginKey.changedPlugins);
					auto prevChangedByWorld = std::move(pluginKey.changedByWorld);
					lod::saveLodForms(a.out, newForms);
					pluginKey = lod::pluginLodKeyWithCache(assets, files, a.out);
					lod::savePluginHashes(a.out, pluginKey);
					if (pluginKey.changedPlugins.empty())
						pluginKey.changedPlugins = std::move(prevChanged);
					if (pluginKey.changedByWorld.empty())
						pluginKey.changedByWorld = std::move(prevChangedByWorld);
					sharedKeyParts.plugins = pluginKey.key;
					sharedKey = lod::worldLodSharedKey(sharedKeyParts);
					if (a.world == "all" && !lastWorlds_.empty())
						lod::saveLodWorlds(a.out, lod::lodWorldsKey(assets, names, pluginKey.key, a.excludeWorlds), lastWorlds_);
				}
				std::println("world model: {} plugins in {:.1f} s; LOD models: {} static, {} dynamic, {} glow, {} 3D tree{}; ready after {:.1f} s", parts_->stats.plugins,
					parts_->stats.seconds, parts_->lodModels.files(), parts_->dynamicModels.dynamicFiles(), parts_->dynamicModels.glowFiles(), parts_->lodModels.tree3dFiles(),
					cfg.ultraTreeLevels.empty() ? " (ultra trees off)" : std::format(" (ultra trees at level {})", [&] { std::string s; for (int l : cfg.ultraTreeLevels) s += std::format("{}{}", s.empty() ? "" : ",", l); return s; }()),
					secondsSince(t0));
				if (parts_->gpu)
					std::println("GPU: {} ({})", parts_->gpu->adapterName(),
						parts_->gpu->isSoftware() ? "software WARP" : std::format("{} MB VRAM", parts_->gpu->dedicatedVramMB()));
				if (parts_->bos.files) {
					const std::string crossNote = parts_->bos.skippedCrossCell
						? (parts_->bos.sampleCrossCell.empty()
							? std::format("; {} cross-cell posA rules skipped", parts_->bos.skippedCrossCell)
							: std::format("; {} cross-cell posA rules skipped (e.g. {})", parts_->bos.skippedCrossCell, parts_->bos.sampleCrossCell))
						: std::string{};
					std::println("BOS swaps: {} _SWAP.ini files ({} ref swaps, {} form swaps, {} transforms; {} randomized rules skipped{})",
						parts_->bos.files, parts_->bos.refSwaps, parts_->bos.formSwaps, parts_->bos.transforms, parts_->bos.skippedRandom, crossNote);
				}
				addTerrainOnlyPlugin(parts_->lo, mo2, &problems);  // after the world model: only terrain reads it
			}
			return *parts_;
		}

		const Args& a;
		const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
		std::vector<std::string> problems;
		vfs::Mo2Instance mo2;
		std::vector<std::pair<std::string, fs::path>> files;
		std::vector<std::string> names;
		double tPlugins;
		vfs::Mo2Assets assets;
		double tIndex;
		std::optional<lod::TexGenRules> texGen;
		std::unique_ptr<lod::PbrPatcher> pbr;  // null: PGLite not active
		lod::WorldLodConfig cfg;
		const lod::TreeBakeConfig bake;
		lod::TerrainLodConfig terrainCfg;
		lod::SeasonsConfig seasons;  // Seasons of Skyrim (none when not installed or --seasons 0)
		std::map<std::string, lod::SeasonSwaps> swaps;  // per season suffix (swapsOf)
		lod::PluginKeyResult pluginKey;
		lod::BosKeyResult bosKey;
		lod::PbrLodTone pbrTone;
		std::string sharedOutputsReason;
		lod::WorldLodKeyParts sharedKeyParts;
		uint64_t sharedKey = 0;  // inputs every world's key starts from (lod::worldLodSharedKey)
		bool builtAny_ = false;
		bool removedAny_ = false;
		std::vector<std::string> lastWorlds_;
		std::unique_ptr<Parts> parts_;
	};

}

// Object LOD for a whole world into a mod folder (incremental). With --compare <objects dir>,
// compares chunk sets per level; with --report <tsv> also each chunk's coverage both ways.
int worldLod(const Args& a)
{
	WorldLodRun run(a);
	const auto worlds = run.worlds();
	const auto reasons = run.checkReasons(worlds);
	size_t pending = 0;
	std::string firstPending;
	for (size_t i = 0; i < worlds.size(); ++i) {
		if (!reasons[i].empty()) {
			if (firstPending.empty())
				firstPending = std::format("{}: {}", worlds[i], reasons[i]);
			++pending;
		}
	}
	if (pending)
		std::println("rebuilding {} of {} world{} ({}); loading load order...", pending, worlds.size(), worlds.size() == 1 ? "" : "s", firstPending);
	int failed = 0;
	for (size_t i = 0; i < worlds.size(); ++i)
		failed += run.build(worlds[i], worlds.size() > 1, reasons[i]);
	if (run.modifiedOutputs()) {
		if (const auto un = lod::removeUnusedLodTextures(a.out); un.pbr || un.texGen || un.tiling || un.opaqueTiling)
			std::println("LOD textures no chunk points at any more: {} PBR albedo copies, {} stitched textures, {} tiling copies, {} opaque tiling copies removed",
				un.pbr, un.texGen, un.tiling, un.opaqueTiling);
	}
	run.printImpostorTotals();
	run.printLodFitPicks();
	std::println("{} worlds, {} not found; {:.1f} s", worlds.size(), failed, run.seconds());
	return failed ? 1 : 0;
}

}
