#include "Cli.h"
#include "BosSwaps.h"
#include "GrassLod.h"
#include "ObjectChunk.h"
#include "PluginKey.h"
#include "Seasons.h"
#include "util/Text.h"
#include "util/Parallel.h"

#include "LodOutput.h"
#include "Gpu.h"
#include "ImageIo.h"
#include "Nif.h"
#include "TexGenRules.h"
#include "TreeImpostors.h"
#include "PbrPatcher.h"
#include "PointIndex.h"
#include "StandIns.h"
#include "WorldLod.h"
#include "WorldSelection.h"
#include "esp/LoadOrder.h"
#include "vfs/Mo2Assets.h"
#include "vfs/Mo2Instance.h"
#include "vfs/TrackingAssetSource.h"
#include "world/Builder.h"
#include "TerrainLod.h"
#include "WorldInputs.h"
#include "util/Hash.h"
#include "world/Terrain.h"
#include "world/TerrainLayers.h"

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
			assets(mo2, names), tIndex(secondsSince(t0)), texGen(loadTexGen(a, mo2, assets, names)), pbr(lod::PbrPatcher::forPGLite(assets)), bake(treeBakeConfig(a, assets))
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
			cfg.bakeLodTextures = a.bakeLodTextures;
			terrainCfg.threads = a.threads;
			terrainCfg.bake.vertexColorStrength = a.terrainVertexColors ? 1.0f : 0.0f;
			terrainCfg.defaultDiffuse = mo2.iniSetting("Landscape", "sDefaultLandDiffuseTexture");
			terrainCfg.defaultNormal = mo2.iniSetting("Landscape", "sDefaultLandNormalTexture");
			pluginKey = lod::pluginLodKeyWithCache(assets, files, a.out);
			bosKey = lod::bosSwapsKeyWithCache(assets, a.out);
			seasonsKey = lod::seasonsKeyWithCache(assets, a.out, a.seasons);
			if (pluginKey.cacheStale)
				lod::savePluginHashes(a.out, pluginKey);
			if (bosKey.cacheStale)
				lod::saveBosHashes(a.out, bosKey.files);
			if (seasonsKey.cacheStale)
				lod::saveSeasonHashes(a.out, seasonsKey);
			pbrTone = lod::detectPbrLodTone(assets);
			sharedOutputsReason = lod::sharedOutputsMissingReason(a.out, &assets, &pbrTone);
			sharedKeyParts = lod::worldLodSharedKeyParts(assets, names, cfg,
				{a.trees ? &bake : nullptr, a.clip, texGen ? &*texGen : nullptr, true, pbr.get(), a.terrainTiles ? &terrainCfg : nullptr, bosKey.key, pluginKey.key, seasonsKey.key});
			sharedKey = lod::worldLodSharedKey(sharedKeyParts);
			if (pbr)
				std::println("PGLite TruePBR: on ({} configs in PBRNifPatcher)", pbr->configFiles());
			if (seasonsKey.enabled)
				std::println("Seasons of Skyrim: detected (mode={}, {} config files)", seasonsKey.seasonType, seasonsKey.files.size());
			else if (seasonsKey.detected)
				std::println("Seasons of Skyrim: detected but disabled ({})", a.seasons ? "Season Type = 0" : "--seasons 0");
			std::println("inputs: {} plugins, {} loose files in {} folders, {} archives ({:.1f} s: plugins {:.1f}, file index {:.1f}, TexGen rules {:.1f})", names.size(),
				assets.looseCount(), mo2.searchOrder().size(), assets.archiveCount(), secondsSince(t0), tPlugins, tIndex - tPlugins, secondsSince(t0) - tIndex);
			// Inactive terrain LOD generation plugin (SSE-Terrain-Tamriel(-Extend).esm): read for Tamriel terrain only.
			if (const auto t = mo2.terrainOnlyPlugin()) {
				terrainOnlyName = t->first;
				terrainOnlyStamp = assets.stamp(t->first);
				std::println("terrain only (not active in game): {}", terrainOnlyName);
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
			return *sel;
		}

		lod::WorldLodKeyParts keyPartsForWorld(std::string_view world) const
		{
			auto p = sharedKeyParts;
			p.plugins = pluginKey.keyForWorld(world);
			p.seasons = seasonsKey.keyForWorld(world);
			if (!terrainOnlyName.empty() && iequals(world, "Tamriel"))
				p.terrain = Fnv{}.add(p.terrain).str(vfs::normalizePath(terrainOnlyName)).add(terrainOnlyStamp).h;
			return p;
		}

		std::vector<std::string> checkReasons(const std::vector<std::string>& list)
		{
			std::vector<std::string> reasons(list.size());
			if (a.force || !a.compare.empty()) {
				std::ranges::fill(reasons, a.force ? std::string("forced") : std::string("compare"));
				return reasons;
			}
			// Worlds whose Seasons configs changed are checked as if they had not; what the change does to
			// them is settled below, with the world model.
			std::vector<std::optional<lod::SeasonsRecord>> seasonsWas(list.size());
			parallelFor(list.size(), cfg.threads, [&](size_t i) {
				auto wp = keyPartsForWorld(list[i]);
				if (const auto was = lod::readSeasonsRecord(a.out, list[i]); was && (was->key != wp.seasons || (wp.seasons && !was->outcome))) {
					seasonsWas[i] = was;
					wp.seasons = was->key;
				}
				const uint64_t wk = lod::worldLodInputsKey(lod::worldLodSharedKey(wp), list[i]);
				const auto& ch = pluginKey.changedForWorld(list[i]);
				const lod::WorldRebuildCheck check{&wp, &assets, pbr.get(), &bosKey.changedFiles, &ch, &seasonsKey.changedFiles, &sharedOutputsReason};
				reasons[i] = lod::worldLodRebuildReason(a.out, list[i], wk, cfg.largeRefs, check);
			});
			size_t sameSwaps = 0;
			for (size_t i = 0; i < list.size(); ++i) {
				if (!seasonsWas[i] || !reasons[i].empty())
					continue;
				const auto& was = *seasonsWas[i];
				const uint64_t now = seasonsOutcome(list[i]);
				const auto wp = keyPartsForWorld(list[i]);  // after the model: it can renew the plugin key
				// Without an outcome: a record of an earlier version (made with these configs, or others), or a world that had no seasons.
				if (was.outcome ? *was.outcome != now : was.key ? was.key != wp.seasons : now != 0) {
					reasons[i] = "inputs changed: seasons";
					for (const char* sep = " ("; const auto& f : seasonsKey.changedFiles) {
						reasons[i] += sep + f;
						sep = ", ";
					}
					if (!seasonsKey.changedFiles.empty())
						reasons[i] += ")";
					continue;
				}
				lod::markWorldLodCurrent(a.out, list[i], lod::worldLodInputsKey(lod::worldLodSharedKey(wp), list[i]), &wp, nullptr, now);
				sameSwaps += was.key != wp.seasons;
			}
			if (sameSwaps)
				std::println("Seasons of Skyrim: configs changed, but nothing for {} world{}", sameSwaps, sameSwaps == 1 ? "" : "s");
			return reasons;
		}

		uint64_t seasonsOutcome(const std::string& world)
		{
			auto& p = parts();
			uint32_t worldId = 0;
			if (!p.model.findWorld(world, &worldId))
				return 0;
			std::optional<world::TerrainLayers> layers;
			if (a.terrainTiles)
				layers.emplace(world::TerrainLayers::build(p.lo, worldId));
			return lod::seasonsOutcome(p.seasons, p.model, worldId, layers ? &*layers : nullptr);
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
			const auto activeSeasons = p.seasons.activeSeasonsForWorld(world);
			vfs::TrackingAssetSource tracker(assets);
			lod::WorldSeasonShare worldShare(p.model, tracker, texGen ? &*texGen : nullptr, pbr.get(), &cfg.autoLod, cfg.bakeLodTextures);
			lod::WorldLodInputs in{&p.model, worldId, &p.lodModels, &tracker, p.impostors ? &*p.impostors : nullptr, p.gpu.get(), a.out};
			if (a.clip)
				in.terrain = &terrain;
			in.texGen = texGen ? &*texGen : nullptr;
			in.pbr = pbr.get();
			in.pbrTone = pbrTone;
			in.dynamicModels = &p.dynamicModels;
			in.settings = settings.value_or(lod::LodSettings{});
			in.activeSeasons = activeSeasons;
			in.seasonShare = &worldShare;
			in.bakedPairs = &p.bakedPairs;
			in.rawAssets = &assets;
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
		if (cfg.bakeLodTextures && (st.bakedTextures.written || st.bakedTextures.unchanged || st.bakedTextures.failed))
			std::println("baked 3D LOD textures: {} written{}, {} unchanged, {} failed{}", st.bakedTextures.written,
				st.bakedTextures.fallbackOnly ? std::format(" ({} shipped fallback)", st.bakedTextures.fallbackOnly) : std::string{},
				st.bakedTextures.unchanged, st.bakedTextures.failed,
				st.bakedTextures.failedPaths.empty() ? "" : ", e.g. " + st.bakedTextures.failedPaths.front());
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

			std::optional<world::TerrainLayers> sharedLayers;
			std::optional<lod::TerrainSeasonShare> terrainShare;
			if (a.terrainTiles && settings) {
				const auto tl = std::chrono::steady_clock::now();
				sharedLayers.emplace(world::TerrainLayers::build(p.lo, worldId));
				const double layerSeconds = secondsSince(tl);
				terrainShare.emplace(tracker);
				buildTerrain(world, terrain, *sharedLayers, *settings, tracker, lod::SeasonId::Default, nullptr, &*terrainShare, layerSeconds);
			} else {
				if (const size_t n = lod::removeTerrainLod(a.out, world))
					std::println("terrain LOD: {} files of an earlier build deleted", n);
			}

			// Clean up any seasonal outputs for seasons no longer active for this world.
			for (lod::SeasonId s : lod::kAllSeasons) {
				if (!std::ranges::contains(activeSeasons, s)) {
					if (const size_t n = lod::removeSeasonWorldLod(a.out, world, s))
						std::println("  season {}: no longer active, {} files deleted", lod::seasonSuffix(s), n);
				}
			}

			// Seasonal passes (WIN / SPR / SUM / AUT): swap refs in-place via RAII, reuse ObjectAtlas,
			// TreeImpostorCache, WorldSeasonShare, TerrainLayers, and TerrainTile geometry, and fast-copy unchanged chunks/tiles.
			std::vector<lod::SeasonId> builtObjectSeasons;
			bool reusedSeasonChunks = false;
			for (lod::SeasonId s : activeSeasons) {
				const auto& sc = p.seasons.get(s);
				const auto ts = std::chrono::steady_clock::now();
				lod::ScopedSeasonRefs scopedRefs(p.model, worldId, sc);
				lod::WinterSnowContext winterSnow;
				const lod::WinterSnowContext* winterSnowPtr = nullptr;
				if (s == lod::SeasonId::Winter && p.seasons.winterSnowAvailable) {
					winterSnow.seasons = &p.seasons;
					winterSnow.swappedRefs = &scopedRefs.swappedRefs();
					winterSnowPtr = &winterSnow;
				}
				if (sc.swapObjectLod) {
					lod::WorldLodInputs sin = in;
					sin.season = s;
					sin.winterSnow = winterSnowPtr;
					sin.defaultTreeScale = &st.treeScale;
					sin.buildOcclusion = false;
					const auto sst = lod::buildWorldLod(sin, cfg, [](const std::string& msg) { std::println("{}", msg); });
					builtObjectSeasons.push_back(s);
					size_t builtChunks = 0, copiedChunks = 0, unchangedChunks = 0;
					for (const auto& [_, ls] : sst.levels) {
						builtChunks += ls.built;
						copiedChunks += ls.copied;
						unchangedChunks += ls.unchanged;
					}
					if (unchangedChunks > 0)
						reusedSeasonChunks = true;
					std::println("  season {} objects: {} ref swaps; chunks {} built, {} copied, {} unchanged{} ({:.1f} s)",
						lod::seasonSuffix(s), scopedRefs.swapCount(), builtChunks, copiedChunks, unchangedChunks,
						winterSnowPtr ? "; winter snow shader on" : "", sst.totalSeconds);
				} else {
					lod::removeSeasonWorldLod(a.out, world, s);
				}
				if (a.terrainTiles && settings && sc.swapTerrainLod && sharedLayers && terrainShare) {
					buildTerrain(world, terrain, *sharedLayers, *settings, tracker, s, &sc.ltexSwaps, &*terrainShare, 0.0);
				} else {
					lod::removeTerrainLod(a.out, world, s);
				}
				(void)ts;
			}

			const bool reusedChunks = reusedSeasonChunks || std::ranges::any_of(st.levels, [](const auto& kv) { return kv.second.unchanged > 0; });
			const bool mergeDeps = cfg.levels.size() < 3 || (!a.force && reusedChunks);
			lod::writeWorldLodDeps(a.out, world, tracker.snapshot(), mergeDeps, pbr.get(), &assets);
			lod::markWorldLodCurrent(a.out, world, inputsKey, &worldParts, &builtObjectSeasons, lod::seasonsOutcome(p.seasons, p.model, worldId, sharedLayers ? &*sharedLayers : nullptr));  // every output written: the next run with these inputs has nothing to do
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

		// Terrain LOD (--terrain-tiles, default on) for one season of a world.
		void buildTerrain(const std::string& world, const world::Terrain& terrain, const world::TerrainLayers& layers,
			const lod::LodSettings& settings, const vfs::AssetSource& terrainAssets, lod::SeasonId season,
			const std::unordered_map<uint32_t, uint32_t>* ltexSwaps, lod::TerrainSeasonShare* share, double layerSeconds)
		{
			auto& p = parts();
			const auto st = lod::buildTerrainLod({terrain, layers, p.model, terrainAssets, settings, world, season, ltexSwaps, share}, a.out, terrainCfg);
			if (season == lod::SeasonId::Default) {
				for (const auto& [level, ls] : st.levels)
					std::println("terrain level {:2}: {} tiles: {} built, {} unchanged, {} removed; built: {} vertices", level, ls.nodes, ls.built, ls.unchanged, ls.removed, ls.vertices);
				std::println("terrain LOD: {:.1f} s (layers {:.1f} s); {} texture levels decoded, {} landscape texture files unreadable; pixels built from LAND {}, installed tiles {}, default texture {}", layerSeconds + st.seconds, layerSeconds,
					st.decodes, st.unreadable, st.bake.landPixels, st.bake.installedPixels, st.bake.defaultPixels);
			} else {
				size_t built = 0, copied = 0, unchanged = 0, removed = 0;
				for (const auto& [_, ls] : st.levels) {
					built += ls.built;
					copied += ls.copied;
					unchanged += ls.unchanged;
					removed += ls.removed;
				}
				std::println("  season {} terrain: {} built, {} copied, {} unchanged, {} removed ({:.1f} s)",
					lod::seasonSuffix(season), built, copied, unchanged, removed, st.seconds);
			}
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

		void updateGrassLod()
		{
			if (!a.grassLod) {
				if (const size_t removed = lod::removeGrassLod(a.out); removed > 0)
					std::println("grass LOD disabled: {} file{} removed", removed, removed == 1 ? "" : "s");
				return;
			}
			const auto s = lod::buildGrassLod(files, assets, a.out, a.force);
			if (!s.detected) {
				if (s.removed > 0)
					std::println("grass LOD: Grass Optimizations not installed, {} stale file{} removed", s.removed, s.removed == 1 ? "" : "s");
				return;
			}
			if (s.upToDate) {
				std::println("grass LOD (Grass Optimizations): current ({} models, {} _LOD0, {} _LOD1; {:.2f} s)",
					s.totalModels, s.keptLod0, s.keptLod1, s.seconds);
			} else if (s.sourceTris > 0) {
				std::println("grass LOD (Grass Optimizations): {} models ({} _LOD0 built, {} _LOD1 built, {} kept, {} shipped, {} small, {} removed; tris {} -> {} / {}; {:.2f} s)",
					s.totalModels, s.builtLod0, s.builtLod1, s.keptLod0 + s.keptLod1, s.shippedLod0 + s.shippedLod1,
					s.skippedSmall, s.removed, s.sourceTris, s.lod0Tris, s.lod1Tris, s.seconds);
			} else {
				std::println("grass LOD (Grass Optimizations): {} models ({} kept, {} shipped, {} small, {} removed; {:.2f} s)",
					s.totalModels, s.keptLod0 + s.keptLod1, s.shippedLod0 + s.shippedLod1, s.skippedSmall, s.removed, s.seconds);
			}
		}

		double seconds() const { return secondsSince(t0); }
		bool modifiedOutputs() const { return builtAny_ || removedAny_; }

		// If another world updated lod.forms mid-run (changing pluginKey), re-stamp worlds that
		// already passed checkReasons() in this run so they do not spuriously rebuild next launch.
		void refreshUpToDateMarks(const std::vector<std::string>& worlds, const std::vector<std::string>& reasons) const
		{
			if (!formsUpdated_ || a.force || !a.compare.empty())
				return;
			for (size_t i = 0; i < worlds.size(); ++i) {
				if (!reasons[i].empty())
					continue;
				const auto wp = keyPartsForWorld(worlds[i]);
				const uint64_t wk = lod::worldLodInputsKey(lod::worldLodSharedKey(wp), worlds[i]);
				lod::markWorldLodCurrent(a.out, worlds[i], wk, &wp);
			}
		}

	private:
		struct Parts {
			esp::LoadOrder lo;
			world::BuildStats stats;
			world::WorldModel model;
			lod::BosStats bos;
			lod::SeasonsData seasons;
			lod::LodModelIndex lodModels;
			lod::DynamicModelIndex dynamicModels;
			lod::BakedPairIndex bakedPairs;
			// The GPU also compresses the PBR LOD texture copies (BC7 on the CPU takes minutes per texture), so it exists even without trees.
			std::unique_ptr<render::Gpu> gpu;
			std::optional<lod::TreeImpostorCache> impostors;

			Parts(const Args& a, const std::vector<std::pair<std::string, fs::path>>& files, std::vector<std::string>* problems, const vfs::AssetSource& assets,
				const lod::TreeBakeConfig& bake, const lod::PbrPatcher* pbr, bool lodPickFit) :
				lo(lod::loadInputOrder(files, problems)), model(world::build(lo, &stats)), bos(lod::applyBosSwaps(model, lo, assets)),
				seasons(lod::loadSeasonsData(model, lo, assets, a.seasons)),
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
				const auto newForms = lod::buildLodForms(parts_->model, &parts_->bos, &parts_->seasons);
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
					formsUpdated_ = true;
					if (a.world == "all" && !lastWorlds_.empty())
						lod::saveLodWorlds(a.out, lod::lodWorldsKey(assets, names, pluginKey.key, a.excludeWorlds), lastWorlds_);
				}
				std::println("world model: {} plugins in {:.1f} s; LOD models: {} static, {} dynamic, {} glow; ready after {:.1f} s", parts_->stats.plugins,
					parts_->stats.seconds, parts_->lodModels.files(), parts_->dynamicModels.dynamicFiles(), parts_->dynamicModels.glowFiles(), secondsSince(t0));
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
				if (parts_->seasons.enabled) {
					std::println("Seasons of Skyrim: {} swap INIs, {} snow INIs{}; winter snow shader {}",
						parts_->seasons.swapFilesRead, parts_->seasons.snowFilesRead,
						parts_->seasons.synthesizedWinterAuto ? " (synthesized winter auto-swaps)" : "",
						parts_->seasons.winterSnowAvailable ? "on" : "off");
				}
				const size_t probsBefore = problems.size();
				if (const auto added = addTerrainOnlyPlugin(parts_->lo, mo2, &problems); added.empty() && !terrainOnlyName.empty() && problems.size() > probsBefore)
					std::println("warning: {}", problems.back());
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
		lod::PluginKeyResult pluginKey;
		lod::BosKeyResult bosKey;
		lod::SeasonsKeyResult seasonsKey;
		lod::PbrLodTone pbrTone;
		std::string sharedOutputsReason;
		lod::WorldLodKeyParts sharedKeyParts;
		uint64_t sharedKey = 0;  // inputs every world's key starts from (lod::worldLodSharedKey)
		std::string terrainOnlyName;
		uint64_t terrainOnlyStamp = 0;
		bool builtAny_ = false;
		bool removedAny_ = false;
		bool formsUpdated_ = false;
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
	if (!failed)
		run.refreshUpToDateMarks(worlds, reasons);
	if (run.modifiedOutputs()) {
		if (const auto un = lod::removeUnusedLodTextures(a.out); un.pbr || un.texGen || un.baked || un.tiling || un.opaqueTiling)
			std::println("LOD textures no chunk points at any more: {} PBR albedo copies, {} stitched textures, {} baked textures, {} tiling copies, {} opaque tiling copies removed",
				un.pbr, un.texGen, un.baked, un.tiling, un.opaqueTiling);
	}
	run.updateGrassLod();
	run.printImpostorTotals();
	run.printLodFitPicks();
	std::println("{} worlds, {} not found; {:.1f} s", worlds.size(), failed, run.seconds());
	return failed ? 1 : 0;
}

}
