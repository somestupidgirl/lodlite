#include "WorldLod.h"
#include "BosSwaps.h"
#include "util/Time.h"
#include "util/Parallel.h"
#include "util/Files.h"
#include "util/Text.h"
#include "StandIns.h"
#include "TerrainLod.h"
#include "LodCover.h"
#include "OcclusionFile.h"

#include "ObjectAtlas.h"
#include "TreeAtlas.h"
#include "esp/Format.h"
#include "util/Hash.h"
#include "vfs/AssetSource.h"
#include "world/Builder.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <format>
#include <fstream>
#include <mutex>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	// The cells whose terrain can clip a part within reach of pos: clipping reads only the cell each
	// sample falls in. Padded by one terrain step (the build's transforms round), clamped to the
	// cells with terrain data (Terrain::cellBounds), so a stray far vertex cannot list millions.
	void addClipCells(std::vector<std::pair<int, int>>& cells, const world::Terrain& t, const std::array<float, 3>& pos, float reach)
	{
		const auto [x0, y0, x1, y1] = t.cellBounds();
		if (x0 > x1)
			return;
		reach = std::isnan(reach) ? std::numeric_limits<float>::infinity() : reach + world::Terrain::kStep;
		auto cell = [](float v, int lo, int hi) { return static_cast<int>(std::clamp(std::floor(v / world::Terrain::kCellSize), float(lo), float(hi))); };
		for (int cx = cell(pos[0] - reach, x0, x1); cx <= cell(pos[0] + reach, x0, x1); ++cx)
			for (int cy = cell(pos[1] - reach, y0, y1); cy <= cell(pos[1] + reach, y0, y1); ++cy)
				cells.emplace_back(cx, cy);
	}

	// The whole-build check's own version: bumped for a code change the inputs key cannot see but
	// whose chunk hashes already single out the chunks it changes, so the next run does the chunk
	// check once and rebuilds only those (kBuildVersion would rebuild every chunk).
	// 23: 3D high-to-low UV baking for un-ruled shipped LOD texture sheets (LodTextureBaker) + TexGenRule lookup when full model is null;
	// 22: Seasons of Skyrim multi-season LOD support (WIN/SPR/SUM/AUT terrain/object/tree/MidRing/DynamicLod/StandIns + Winter dynamic snow shader);
	// 21: omit permanently InitiallyDisabled refs from DynamicLod NightGlow overlays + preserve clampMode/noSpecular/glow/softLighting/rimPower on city stand-in shapes + sanitize NaN/extreme XCLW/VHGT;
	// 20: force alpha=255 on non-atlased opaque LOD diffuse textures whose source carries low/zero alpha (fixes invisible PBR/vanilla tiling LOD walls, roofs, columns, ice floes, and glaciers under LOD_Objects alpha test);
	// 19: exclude child-world LOD-proxy backdrop models (lod\*, *LOD.nif) and bound merged child-world footprints to their navmeshed playable city area (fixes CWE exterior stables/gate/bridge stand-in leaks);
	// 18: track pre-override/pre-BOS parent replacedRefs + exclude landscape\roads\* from child-world merging/stand-ins (prevents Solitude/Whiterun backdrop road/rock leaks);
	// 17: AutoLod/Tree fallback when shipped/MNAM LOD file is missing on disk, _lodN without underscore, BOS OR filter handling, and 0-cell occlusion manifest tracking;
	// 16: multi-page 4096x4096 tree atlas (replaces single 8192x8192 / downscaled tree atlas) + Windows long-path file reads;
	// 15: geometry-matched CRC lookup, universal missing-diffuse LOD fallback (plain _lod -> AutoLod/Tree), PBR/TexGen ready-set guard, and non-atlased missing diffuse/normal safety net;
	// 14: OBND-backed ParentTwins & ParentLodStandIns deduplication + drop empty-diffuse LOD shapes (prevents null diffuseTexture CTD);
	// 13: skip cross-cell BOS posA teleports (>2 cells XY or upward Z) and mismatched-cell non-persistent refs in MidRing/DynamicLod;
	// 12: zero-plugin conservative TVDT occlusion file (lodlite\<world>.tvdt) built alongside world LOD;
	// 11: omit own-world Persistent|IsFullLOD (0x10400) Neverfade refs from static LOD, MidRing, and DynamicLod + guard earlierModels fallback against mismatched replacement meshes;
	// 10: exact per-world asset dependency tracking (.deps) + narrow LOD-discovery fingerprint + content-hashed deterministic BOS key;
	// 9: restrict merged child-world refs to 8-connected city cells reachable from twin cells (drops stray disconnected (0,0) refs);
	// 8: exclude non-embedded child worldspaces (require UseLand|UseLod and >0 twins), NotWL hybrid tree missing-diffuse fallback, single-pass MATO snow fix, parent full-model stand-in dedup;
	// 7: standalone waterfall/water-feature dynamic LOD fallback (BSWaterShaderProperty/BSEffectShaderProperty) + 20-cell tall waterfall reach;
	// 6: standalone noalpha rule synthesis + unloadable DDS format guard (BC6H/corrupt);
	// 5: TexGen noalpha whole-texture (x-syntax) rules parsed;
	// 4: refraction shapes excluded from static LOD + AutoLod area-weighted budgets & sloppy fallback;
	// 3: dynamic LOD clutter filter tightened (sky clouds, fog, river rapids, lanterns, grain mills);
	// 2: chunk hash covers the auto-LOD settings of generated models (outputs built while it did not
	// kept chunks whose generated models changed); 1: alternate textures (MODS) on LOD shapes.
	constexpr uint64_t kInputsVersion = 23;
	// Bump when the same inputs would produce different chunk files (builder or writer
	// changes): every chunk is then rebuilt once.
	constexpr uint64_t kBuildVersion = 33;  // 33: emit objsnowHD (flags2 0x80000021) with preserved vertex alpha on shipped HD mountain snow LODs (*_lod_0h/_0l); 32: LOD4-only -LargeRef shapes + 512px mip-sliced tiling LOD textures and 512px PBR LOD cap; 31: dynamic/animated/quest-switched refs promoted to lodlite\<world>.dynamic and excluded from static chunks; 30: shapes with no normal map get textures\lodlite\flat_n.dds; 29: chunk hash covers the terrain each clipped ref reaches (was the chunk + 3 cells); 28: atlas keys planned after clipping (no slot for a part clipped away); 27: objsnowHD of 26 reverted; 25: ground-blend skirts left out (groundBlendShape); 24: objects with no LOD model get one simplified from the full model (AutoLod); 23: models drawn as the game does (skinned shapes posed, active NiSwitchNode child only); 22: -LargeRef shapes hold the mid ring (MidRing: RNAM of every plugin); 21: large refs overridden by a non-master plugin are not large; 20: object LOD atlas; 19: refs ordered and hashed by FormKey, dress inputs hashed; 18: large-ref extra data named DOLRED; 17: TexGen-rule LOD textures stitched by lodlite; 16: snow / ash cover shapes; 15: small rock clutter left out; 13: ground clip depth 16 (was 128); 12: and under the water; 11: triangles under the terrain clipped; 10: LOD-only textures follow the PBR patcher (9: stand-in models get a BSFadeNode root)



	constexpr std::string_view kManifestSuffix = ".objects.manifest";  // lodlite\<world>.objects.manifest

	struct ChunkKey {
		int level, x, y;
		auto operator<=>(const ChunkKey&) const = default;
	};

	struct ManifestEntry {
		uint64_t hash = 0;
		bool empty = false;
		std::vector<uint32_t> slots;  // object atlas slots its UVs point into
		bool trees = true;            // has billboards (UVs into the tree atlas); lines without the field: assume so
		// Generated textures (PBR copies, TexGen) its models point at (ChunkPlan::textures); none: a line
		// written before they were listed.
		std::optional<std::set<std::string>> textures;
	};
	struct Manifest {
		uint64_t atlas = 0;        // tree atlas hash
		uint32_t atlasPages = 0;   // number of tree atlas pages (0 when no tree atlas)
		bool atlasReused = false;  // seasonal pass reusing Default's tree atlas
		uint64_t objectAtlas = 0;  // ObjectAtlas::generation the slot ids belong to
		int64_t occlusionCells = -1;  // -1: legacy manifest (require .tvdt); 0: world has no occlusion cells
		std::map<ChunkKey, ManifestEntry> chunks;
	};

	// "1,5,9" -> {1, 5, 9}; "-" -> {}.
	std::vector<uint32_t> parseIds(std::string_view list)
	{
		std::vector<uint32_t> ids;
		if (list == "-")
			return ids;
		for (std::string_view rest = list; !rest.empty();) {
			const size_t comma = std::min(rest.find(','), rest.size());
			uint32_t id = 0;
			std::from_chars(rest.data(), rest.data() + comma, id);
			ids.push_back(id);
			rest.remove_prefix(std::min(comma + 1, rest.size()));
		}
		return ids;
	}

	std::string joinIds(const std::vector<uint32_t>& ids)
	{
		std::string s;
		for (uint32_t id : ids)
			std::format_to(std::back_inserter(s), "{}{}", s.empty() ? "" : ",", id);
		return s.empty() ? "-" : s;
	}

	// Text: "atlas <hex>", "objatlas <hex>", "t <texture path>" per generated texture (numbered in
	// order from 0), then per chunk "<level> <x> <y> <hex> <0|1 empty> <slot ids, comma-separated,
	// or -> <0|1 trees> <texture numbers, comma-separated, or -; ?: not listed>".
	Manifest loadManifest(const fs::path& p)
	{
		Manifest m;
		std::ifstream in(p);
		std::string line;
		std::vector<std::string> textures;
		while (std::getline(in, line)) {
			std::istringstream s(line);
			std::string tag;
			s >> tag;
			if (tag == "t") {
				std::getline(s >> std::ws, textures.emplace_back());
				continue;
			}
			if (tag == "atlas") {
				s >> std::hex >> m.atlas;
				continue;
			}
			if (tag == "atlaspages") {
				s >> m.atlasPages;
				continue;
			}
			if (tag == "atlasreused") {
				int v = 0;
				s >> v;
				m.atlasReused = v != 0;
				continue;
			}
			if (tag == "objatlas") {
				s >> std::hex >> m.objectAtlas;
				continue;
			}
			if (tag == "occlusion") {
				s >> m.occlusionCells;
				continue;
			}
			ChunkKey k{};
			ManifestEntry e;
			int empty = 0;
			k.level = std::atoi(tag.c_str());
			if (s >> k.x >> k.y >> std::hex >> e.hash >> std::dec >> empty) {
				e.empty = empty != 0;
				std::string ids;
				if (s >> ids)
					e.slots = parseIds(ids);
				std::string trees;
				e.trees = !(s >> trees) || trees != "0";
				if (std::string tex; s >> tex && tex != "?") {
					e.textures.emplace();
					for (uint32_t i : parseIds(tex))
						if (i < textures.size())
							e.textures->insert(textures[i]);
				}
				m.chunks[k] = std::move(e);
			}
		}
		if (m.atlas && m.atlasPages == 0)
			m.atlasPages = 1;  // manifests written before multi-page tree atlases
		return m;
	}

	void saveManifest(const fs::path& p, const Manifest& m)
	{
		std::string text = std::format("atlas {:016x}\natlaspages {}\nobjatlas {:016x}\n", m.atlas, m.atlasPages, m.objectAtlas);
		if (m.atlasReused)
			text += "atlasreused 1\n";
		if (m.occlusionCells >= 0)
			std::format_to(std::back_inserter(text), "occlusion {}\n", m.occlusionCells);
		std::map<std::string, uint32_t> number;
		for (auto& [k, e] : m.chunks)
			if (e.textures)
				for (auto& t : *e.textures)
					number.emplace(t, 0);
		uint32_t n = 0;
		for (auto& [t, i] : number) {
			i = n++;
			std::format_to(std::back_inserter(text), "t {}\n", t);
		}
		for (auto& [k, e] : m.chunks) {
			std::string tex = "?";
			if (e.textures) {
				std::vector<uint32_t> ids;
				for (auto& t : *e.textures)
					ids.push_back(number.at(t));
				tex = joinIds(ids);
			}
			std::format_to(std::back_inserter(text), "{} {} {} {:016x} {} {} {} {}\n", k.level, k.x, k.y, e.hash, e.empty ? 1 : 0, joinIds(e.slots), e.trees ? 1 : 0, tex);
		}
		replaceFile(p, text);
	}


	std::string meshesPath(const std::string& p)
	{
		std::string n = vfs::normalizePath(p);
		return n.starts_with("meshes\\") ? n : "meshes\\" + n;
	}
}

std::string objectChunkPath(std::string_view world, int level, int x, int y, SeasonId season)
{
	return std::format("meshes\\terrain\\{}\\objects\\{}", vfs::normalizePath(world), chunkFileName(world, level, x, y, season));
}

namespace {
	// Adds what a chunk's manifest line lists; a line that lists nothing known makes the whole set
	// unknown (nullopt).
	void addTextures(std::optional<std::set<std::string>>& used, const ManifestEntry& e)
	{
		if (used && e.textures)
			used->insert(e.textures->begin(), e.textures->end());
		else
			used.reset();
	}

	// The generated textures the chunks of every world built into this output point at.
	std::optional<std::set<std::string>> texturesInUse(const fs::path& out)
	{
		std::optional<std::set<std::string>> used{std::in_place};
		std::error_code ec;
		for (auto& f : fs::directory_iterator(pathBelow(out, "lodlite"), ec))
			if (lower(pathU8(f.path().filename())).ends_with(kManifestSuffix))
				for (auto& [k, e] : loadManifest(f.path()).chunks)
					addTextures(used, e);
		return used;
	}
}

std::string treeAtlasPath(std::string_view world, uint32_t page, SeasonId season)
{
	return treeAtlasPagePath(std::format("textures\\lodlite\\trees\\{}{}.dds", vfs::normalizePath(world), seasonFileSuffix(season)), page, false);
}

std::string manifestPath(std::string_view world, SeasonId season)
{
	return std::format("lodlite\\{}{}{}", vfs::normalizePath(world), seasonFileSuffix(season), kManifestSuffix);
}

std::string inputsPath(std::string_view world) { return std::format("lodlite\\{}.inputs", vfs::normalizePath(world)); }

std::string depsPath(std::string_view world) { return std::format("lodlite\\{}.deps", vfs::normalizePath(world)); }

namespace {
	constexpr std::string_view kDepsHeaderV1 = "deps 1";
	constexpr std::string_view kDepsHeader = "deps 2";

	// PGLite's part of a world's record. state: its files, settings and mod order, cheap to take at
	// every start. outcome: what its rules do to the meshes the world read (PbrPatcher::outcomeKey),
	// taken only when the state differs. Both 0 without PGLite.
	struct PbrRecord {
		uint64_t state = 0, outcome = 0;
	};
	struct WorldDepsRecord {
		std::vector<vfs::AssetDep> deps;
		std::optional<PbrRecord> pbr;
		std::optional<uint64_t> pbrOrder;  // versions before PbrRecord: the mod order alone
	};

	uint64_t computePbrOrderHash(const std::vector<vfs::AssetDep>& deps, const PbrPatcher* pbr)
	{
		if (!pbr)
			return 0;
		Fnv h;
		for (const auto& d : deps)
			if (d.path.starts_with("textures\\"))
				h.str(d.path).add(pbr->textureBracket(d.path));
		return h.h;
	}

	uint64_t pbrState(const std::vector<vfs::AssetDep>& deps, const PbrPatcher* pbr)
	{
		return pbr ? Fnv{}.add(pbr->key()).add(computePbrOrderHash(deps, pbr)).h : 0;
	}

	uint64_t pbrOutcome(const std::vector<vfs::AssetDep>& deps, const PbrPatcher* pbr)
	{
		if (!pbr)
			return 0;
		std::vector<std::string> meshes;
		for (const auto& d : deps)
			if (d.path.starts_with("meshes\\") && d.path.ends_with(".nif"))
				meshes.push_back(d.path);
		return pbr->outcomeKey(meshes);
	}

	std::string pbrRecordLine(const PbrRecord& r) { return std::format("Q {:016x} {:016x}\n", r.state, r.outcome); }

	// Replaces PGLite's record in a world's .deps, which stays as it is otherwise.
	void updatePbrRecord(const fs::path& out, std::string_view world, const PbrRecord& r)
	{
		std::string text, line;
		{
			std::ifstream in(pathBelow(out, depsPath(world)));
			if (!std::getline(in, line))
				return;
			text = line + "\n" + pbrRecordLine(r);
			while (std::getline(in, line))
				if (!line.starts_with("P ") && !line.starts_with("Q "))
					text += line + "\n";
		}
		replaceFile(pathBelow(out, depsPath(world)), text);
	}

	std::optional<WorldDepsRecord> readWorldLodDeps(const fs::path& out, std::string_view world)
	{
		std::ifstream in(pathBelow(out, depsPath(world)));
		std::string hdr;
		if (!std::getline(in, hdr) || (hdr != kDepsHeader && hdr != kDepsHeaderV1))
			return std::nullopt;
		WorldDepsRecord rec;
		std::string line;
		while (std::getline(in, line)) {
			if (line.size() < 3)
				continue;
			const char kind = line[0];
			if (kind == 'P') {
				std::istringstream s(line.substr(1));
				uint64_t order = 0;
				if (s >> std::hex >> order)
					rec.pbrOrder = order;
				continue;
			}
			if (kind == 'Q') {
				std::istringstream s(line.substr(1));
				PbrRecord r;
				if (s >> std::hex >> r.state >> r.outcome)
					rec.pbr = r;
				continue;
			}
			if (kind != 'S' && kind != 'C')
				continue;
			std::istringstream s(line.substr(1));
			uint64_t stamp = 0;
			if (s >> std::hex >> stamp) {
				std::string path;
				std::getline(s >> std::ws, path);
				if (!path.empty())
					rec.deps.push_back({std::move(path), stamp, kind == 'C'});
			}
		}
		return rec;
	}

	std::string formatChangedList(const std::vector<std::string>& items, size_t total)
	{
		std::string s;
		for (size_t i = 0; i < items.size() && i < 3; ++i)
			s += (s.empty() ? "" : ", ") + items[i];
		if (total > 3)
			s += std::format(", +{} more", total - 3);
		return s;
	}
}

WorldLodKeyParts worldLodSharedKeyParts(const vfs::AssetSource& assets, const std::vector<std::string>& plugins, const WorldLodConfig& cfg, const WorldLodChoices& choices)
{
	WorldLodKeyParts parts;
	parts.version = Fnv{}.add(kBuildVersion).add(kInputsVersion).h;
	if (choices.pluginsKey) {
		parts.plugins = *choices.pluginsKey;
	} else {
		Fnv h;
		for (const auto& p : plugins)
			if (!world::isGeneratedLodPlugin(p))
				h.str(vfs::normalizePath(p)).add(assets.stamp(p));
		parts.plugins = h.h;
	}
	// Narrow discovery fingerprint covering archives and files that can introduce newly discovered
	// LOD/dynamic assets; exact per-world mesh/texture dependencies are verified via lodlite\<world>.deps.
	parts.assets = assets.lodDiscoveryFingerprint();
	parts.texGen = choices.texGen ? choices.texGen->fingerprint() : uint64_t{0};
	// PGLite itself is checked per world, by what it does to the world's meshes (PbrRecord); 0 is its
	// place in records of earlier versions without PGLite, which stay valid.
	parts.pbr = Fnv{}.add(uint64_t{0}).add(pbrLodToneKey(detectPbrLodTone(assets))).h;
	parts.bos = choices.bosKey ? *choices.bosKey : bosSwapsKey(assets);
	parts.terrain = choices.terrain ? terrainLodKey(*choices.terrain) : uint64_t{0};
	{
		Fnv h;
		for (int l : cfg.levels)
			h.add(l);
		h.add(cfg.rotation.order).add(cfg.rotation.sign).add(cfg.treeRules.minHeight);
		h.add(choices.trees ? treeBakeKey(*choices.trees) : uint64_t{0}).add(choices.trees ? kTreeBillboardVersion : uint32_t{0}).add(choices.clip).add(choices.standIns);
		h.add(cfg.largeRefs).add(cfg.autoLod.key()).add(cfg.lodPickFit).add(cfg.bakeLodTextures);
		h.add(cfg.atlas.enabled).add(cfg.atlas.page).add(cfg.atlas.maxLodTile).add(cfg.atlas.maxFullTile).add(cfg.atlas.minTile);
		h.add(choices.terrain != nullptr);
		parts.options = h.h;
	}
	parts.seasons = choices.seasonsKey.value_or(0);
	return parts;
}

uint64_t worldLodSharedKey(const WorldLodKeyParts& parts)
{
	return Fnv{}
		.add(parts.version)
		.add(parts.plugins)
		.add(parts.assets)
		.add(parts.texGen)
		.add(parts.pbr)
		.add(parts.bos)
		.add(parts.terrain)
		.add(parts.options)
		.add(parts.seasons)
		.h;
}

uint64_t worldLodSharedKey(const vfs::AssetSource& assets, const std::vector<std::string>& plugins, const WorldLodConfig& cfg, const WorldLodChoices& choices)
{
	return worldLodSharedKey(worldLodSharedKeyParts(assets, plugins, cfg, choices));
}

uint64_t worldLodInputsKey(uint64_t sharedKey, std::string_view world) { return Fnv{}.add(sharedKey).str(vfs::normalizePath(world)).h; }

UnusedLodTextures removeUnusedLodTextures(const fs::path& out)
{
	const auto used = texturesInUse(out);
	if (!used)
		return {};
	return {removeUnusedPbrLodTextures(out, *used), removeUnusedTexGenTextures(out, *used),
		removeUnusedBakedLodTextures(out, *used), removeUnusedTilingLodTextures(out, *used),
		removeUnusedOpaqueTilingLodTextures(out, *used)};
}

size_t removeSeasonWorldLod(const fs::path& out, std::string_view world, SeasonId season)
{
	if (season == SeasonId::Default)
		return 0;
	size_t n = 0;
	std::error_code ec;
	const std::string w = vfs::normalizePath(world);
	const std::string sufLow = lower(seasonFileSuffix(season));  // ".win"
	n += removeTerrainLod(out, world, season);
	// Seasonal .bto chunks in meshes\terrain\<w>\objects\ matching *.<suf>.bto
	for (auto& e : fs::directory_iterator(pathBelow(out, std::format("meshes\\terrain\\{}\\objects", w)), ec)) {
		const std::string name = lower(pathU8(e.path().filename()));
		if (name.ends_with(sufLow + ".bto"))
			n += fs::remove(e.path(), ec) ? 1 : 0;
	}
	// Seasonal stand-in folder meshes\lodlite\standins\<w>\<SUF>
	{
		const auto r = fs::remove_all(pathBelow(out, standInFolder(world, season)), ec);
		n += r == static_cast<std::uintmax_t>(-1) ? 0 : static_cast<size_t>(r);
	}
	// Seasonal manifests/lists and tree list
	for (const std::string& f : {manifestPath(world, season), treeListPath(world, season), ringListPath(world, season),
			 dynamicListPath(world, season), standInListPath(world, season)})
		n += fs::remove(pathBelow(out, f), ec) ? 1 : 0;
	// Seasonal tree atlas pages: textures\lodlite\trees\<w>.<suf>[.<page>][_n].dds
	const std::string treePrefix = w + sufLow;
	for (auto& e : fs::directory_iterator(pathBelow(out, "textures\\lodlite\\trees"), ec)) {
		const std::string name = lower(pathU8(e.path().filename()));
		if (name.starts_with(treePrefix + ".") || name.starts_with(treePrefix + "_n."))
			n += fs::remove(e.path(), ec) ? 1 : 0;
	}
	return n;
}

size_t removeWorldLod(const fs::path& out, std::string_view world)
{
	size_t n = 0;
	for (SeasonId s : kAllSeasons)
		n += removeSeasonWorldLod(out, world, s);
	std::error_code ec;
	auto removeTree = [&](const std::string& dataPath) {
		const auto r = fs::remove_all(pathBelow(out, dataPath), ec);
		n += r == static_cast<std::uintmax_t>(-1) ? 0 : static_cast<size_t>(r);
	};
	const std::string w = vfs::normalizePath(world);
	n += removeTerrainLod(out, world);  // its textures are outside the folders removed whole
	removeTree(std::format("meshes\\terrain\\{}", w));  // object chunks and the tree list: all ours in the output
	removeTree(standInFolder(world));
	for (const std::string& f : {manifestPath(world), inputsPath(world), depsPath(world), ringListPath(world), dynamicListPath(world), standInListPath(world), tvdtFilePath(world), objectAtlasStatePath(world), treeAtlasPath(world),
			 treeAtlasPath(world).substr(0, treeAtlasPath(world).size() - 4) + "_n.dds"})
		n += fs::remove(pathBelow(out, f), ec) ? 1 : 0;
	const std::string prefix = w + ".";  // textures\lodlite\{atlas,trees}\<world>.<page>[_n].dds
	for (const char* dir : {"textures\\lodlite\\atlas", "textures\\lodlite\\trees"}) {
		for (auto& e : fs::directory_iterator(pathBelow(out, dir), ec)) {
			const std::string name = lower(pathU8(e.path().filename()));
			if (name.starts_with(prefix))
				n += fs::remove(e.path(), ec) ? 1 : 0;
		}
	}
	return n;
}

std::string sharedOutputsMissingReason(const fs::path& out, const vfs::AssetSource* assets, const PbrLodTone* precomputedTone)
{
	if (!flatNormalTexturePresent(out))
		return "missing flat normal texture";
	const PbrLodTone pbrTone = precomputedTone ? *precomputedTone : (assets ? detectPbrLodTone(*assets) : PbrLodTone{});
	if (!pbrLodTexturesPresent(out, pbrTone))
		return "missing PBR LOD textures";
	if (!texGenTexturesPresent(out, pbrTone))
		return "missing stitched TexGen textures";
	if (!bakedLodTexturesPresent(out, pbrTone))
		return "missing baked LOD textures";
	if (!tilingLodTexturesPresent(out))
		return "missing tiling LOD textures";
	if (!opaqueTilingLodTexturesPresent(out, pbrTone))
		return "missing opaque tiling LOD textures";
	return {};
}

std::string worldLodRebuildReason(const fs::path& out, std::string_view world, uint64_t key, LargeRefMode largeRefs,
	const WorldRebuildCheck& check)
{
	const WorldLodKeyParts* parts = check.parts;
	const vfs::AssetSource* assets = check.assets;
	std::ifstream in(pathBelow(out, inputsPath(world)));
	if (!in)
		return "no completed build record";
	std::string tag;
	uint64_t was = 0;
	if (!(in >> tag >> std::hex >> was) || tag != "inputs")
		return "unreadable build record";
	// Earlier versions put PGLite's files and settings into the key. A record that differs in nothing
	// else, made with the PGLite of now, is as good as one made today.
	bool earlierPbrKey = false;
	if (was != key && parts && assets && check.pbr) {
		std::ifstream record(pathBelow(out, inputsPath(world)));
		std::string ptag;
		uint64_t skip = 0;
		WorldLodKeyParts old{};
		if (record >> ptag >> std::hex >> skip >> ptag >> std::hex >> old.version >> old.plugins >> old.assets >> old.texGen >> old.pbr >> old.bos >> old.terrain >> old.options >> old.seasons && ptag == "parts" &&
			old.pbr == Fnv{}.add(check.pbr->key()).add(pbrLodToneKey(detectPbrLodTone(*assets))).h) {
			old.pbr = parts->pbr;
			earlierPbrKey = worldLodInputsKey(worldLodSharedKey(old), world) == key;
		}
	}
	if (was != key && !earlierPbrKey) {
		if (parts) {
			std::string ptag;
			WorldLodKeyParts old{};
			if (in >> ptag >> std::hex >> old.version >> old.plugins >> old.assets >> old.texGen >> old.pbr >> old.bos >> old.terrain >> old.options && ptag == "parts") {
				if (!(in >> std::hex >> old.seasons))
					old.seasons = 0;
				std::string diff;
				auto add = [&](const char* name, uint64_t a, uint64_t b, const std::string& detail = {}) {
					if (a != b) {
						diff += (diff.empty() ? "" : ", ") + std::string(name);
						if (!detail.empty())
							diff += " (" + detail + ")";
					}
				};
				std::string pluginsDetail;
				if (old.plugins != parts->plugins && check.pluginsChanged && !check.pluginsChanged->empty())
					pluginsDetail = formatChangedList(*check.pluginsChanged, check.pluginsChanged->size());
				std::string bosDetail;
				if (old.bos != parts->bos && check.bosChanged && !check.bosChanged->empty())
					bosDetail = formatChangedList(*check.bosChanged, check.bosChanged->size());
				std::string seasonsDetail;
				if (old.seasons != parts->seasons && check.seasonsChanged && !check.seasonsChanged->empty())
					seasonsDetail = formatChangedList(*check.seasonsChanged, check.seasonsChanged->size());
				add("version", old.version, parts->version);
				add("plugins", old.plugins, parts->plugins, pluginsDetail);
				add("assets", old.assets, parts->assets);
				add("texgen", old.texGen, parts->texGen);
				add("pbr", old.pbr, parts->pbr);
				add("bos", old.bos, parts->bos, bosDetail);
				add("terrain", old.terrain, parts->terrain);
				add("options", old.options, parts->options);
				add("seasons", old.seasons, parts->seasons, seasonsDetail);
				if (!diff.empty())
					return "inputs changed: " + diff;
			}
		}
		return "inputs changed";
	}
	// Read optional "seasons WIN,AUT" line recorded by the last build.
	std::vector<SeasonId> builtSeasons;
	{
		std::string line;
		while (std::getline(in, line)) {
			if (line.starts_with("seasons ")) {
				for (const auto& tok : splitTrimmed(std::string_view(line).substr(8), ',')) {
					if (iequals(tok, "WIN")) builtSeasons.push_back(SeasonId::Winter);
					else if (iequals(tok, "SPR")) builtSeasons.push_back(SeasonId::Spring);
					else if (iequals(tok, "SUM")) builtSeasons.push_back(SeasonId::Summer);
					else if (iequals(tok, "AUT")) builtSeasons.push_back(SeasonId::Autumn);
				}
			}
		}
	}
	std::optional<PbrRecord> newPbrRecord;  // PGLite's state changed without changing a mesh of this world
	if (assets) {
		const auto rec = readWorldLodDeps(out, world);
		if (!rec)
			return "missing asset dependency record";
		std::vector<std::string> changed;
		size_t changedCount = 0;
		for (const auto& d : rec->deps) {
			const uint64_t now = d.copies ? assets->copiesStamp(d.path) : assets->stamp(d.path);
			if (now != d.stamp) {
				if (changed.size() < 3)
					changed.push_back(d.path);
				++changedCount;
			}
		}
		if (changedCount > 0)
			return "inputs changed: assets (" + formatChangedList(changed, changedCount) + ")";
		const uint64_t state = pbrState(rec->deps, check.pbr);
		if (!rec->pbr || rec->pbr->state != state) {
			const PbrRecord now{state, pbrOutcome(rec->deps, check.pbr)};
			// A record of an earlier version: built without PGLite, or with the PGLite of now.
			const bool same = rec->pbr ? rec->pbr->outcome == now.outcome :
				!rec->pbrOrder ? now.outcome == 0 :
				earlierPbrKey && *rec->pbrOrder == computePbrOrderHash(rec->deps, check.pbr);
			if (!same)
				return "inputs changed: pbr (PGLite gives this world's models other textures)";
			if (rec->pbr || rec->pbrOrder || check.pbr)
				newPbrRecord = now;
		}
	}
	std::error_code ec;
	auto checkSeason = [&](SeasonId s) -> std::string {
		const std::string tag = s == SeasonId::Default ? std::string{} : std::format(" ({})", seasonSuffix(s));
		const fs::path manifestFile = pathBelow(out, manifestPath(world, s));
		if (!fs::exists(manifestFile, ec))
			return "missing objects manifest" + tag;
		const Manifest m = loadManifest(manifestFile);
		for (auto& [k, e] : m.chunks) {
			if (!e.textures)
				return "older manifest format" + tag;
			if (!e.empty && !fs::exists(pathBelow(out, objectChunkPath(world, k.level, k.x, k.y, s)), ec))
				return "missing chunk " + chunkFileName(world, k.level, k.x, k.y, s);
		}
		if (m.atlas) {
			const SeasonId atlasSeason = m.atlasReused ? SeasonId::Default : s;
			const std::string base = treeAtlasPath(world, 0, atlasSeason);
			const uint32_t pages = std::max(1u, m.atlasPages);
			for (uint32_t pi = 0; pi < pages; ++pi)
				if (!fs::exists(pathBelow(out, treeAtlasPagePath(base, pi, false)), ec) ||
					!fs::exists(pathBelow(out, treeAtlasPagePath(base, pi, true)), ec))
					return "missing tree atlas" + tag;
		}
		if (!terrainLodPresent(out, world, s))
			return "missing terrain LOD files" + tag;
		if (!standInListCurrent(out, world, s))
			return "missing stand-ins list" + tag;
		if (!ringListCurrent(out, world, largeRefs, s))
			return "missing ring list" + tag;
		if (!dynamicListCurrent(out, world, s))
			return "missing dynamic list" + tag;
		if (s == SeasonId::Default && assets && m.occlusionCells != 0) {
			if (const auto ls = readLodSettings(*assets, world); ls && !tvdtFileCurrent(out, world, *ls))
				return "missing occlusion data";
		}
		return {};
	};
	if (const std::string r = checkSeason(SeasonId::Default); !r.empty())
		return r;
	if (check.sharedOutputsReason) {
		if (!check.sharedOutputsReason->empty())
			return *check.sharedOutputsReason;
	} else if (const std::string shared = sharedOutputsMissingReason(out, assets); !shared.empty()) {
		return shared;
	}
	if (!ObjectAtlas::present(out, world))
		return "missing object atlas";
	for (SeasonId s : builtSeasons)
		if (const std::string r = checkSeason(s); !r.empty())
			return r;
	for (SeasonId s : kAllSeasons)
		if (!std::ranges::contains(builtSeasons, s) && !terrainLodPresent(out, world, s))
			return std::format("missing terrain LOD files ({})", seasonSuffix(s));
	// Up to date: keep what was learned, so the next start does not read the meshes again.
	if (newPbrRecord)
		updatePbrRecord(out, world, *newPbrRecord);
	if (earlierPbrKey) {
		in.close();  // the file written next
		markWorldLodCurrent(out, world, key, parts, &builtSeasons);
	}
	return {};
}

bool worldLodCurrent(const fs::path& out, std::string_view world, uint64_t key, LargeRefMode largeRefs)
{
	return worldLodRebuildReason(out, world, key, largeRefs).empty();
}

std::optional<SeasonsRecord> readSeasonsRecord(const fs::path& out, std::string_view world)
{
	std::ifstream in(pathBelow(out, inputsPath(world)));
	std::optional<SeasonsRecord> rec;
	std::string line;
	while (std::getline(in, line)) {
		std::istringstream s(line);
		std::string tag;
		uint64_t v = 0;
		s >> tag >> std::hex;
		if (tag == "parts") {
			int n = 0;
			while (s >> v)
				++n;
			if (n == 9)  // seasons is the last
				rec = SeasonsRecord{v, std::nullopt};
		} else if (tag == "season-swaps" && rec && s >> v) {
			rec->outcome = v;
		}
	}
	return rec;
}

void markWorldLodCurrent(const fs::path& out, std::string_view world, uint64_t key, const WorldLodKeyParts* parts,
	const std::vector<SeasonId>* activeSeasons, std::optional<uint64_t> seasonsOutcome)
{
	std::string preservedSeasons;
	if (parts && parts->seasons != 0) {
		if (!activeSeasons) {
			std::ifstream oldIn(pathBelow(out, inputsPath(world)));
			std::string line;
			while (std::getline(oldIn, line))
				if (line.starts_with("seasons ")) {
					preservedSeasons = line;
					break;
				}
		}
		if (!seasonsOutcome)
			if (const auto old = readSeasonsRecord(out, world))
				seasonsOutcome = old->outcome;
	}
	std::string text = std::format("inputs {:016x}\n", key);
	if (parts)
		std::format_to(std::back_inserter(text), "parts {:016x} {:016x} {:016x} {:016x} {:016x} {:016x} {:016x} {:016x} {:016x}\n",
			parts->version, parts->plugins, parts->assets, parts->texGen, parts->pbr, parts->bos, parts->terrain, parts->options, parts->seasons);
	if (activeSeasons && !activeSeasons->empty()) {
		text += "seasons ";
		for (size_t i = 0; i < activeSeasons->size(); ++i)
			text += std::format("{}{}", i ? "," : "", seasonSuffix((*activeSeasons)[i]));
		text += "\n";
	} else if (!preservedSeasons.empty()) {
		text += preservedSeasons + "\n";
	}
	if (parts && parts->seasons != 0 && seasonsOutcome)
		std::format_to(std::back_inserter(text), "season-swaps {:016x}\n", *seasonsOutcome);
	replaceFile(pathBelow(out, inputsPath(world)), text);
}

void writeWorldLodDeps(const fs::path& out, std::string_view world, const std::vector<vfs::AssetDep>& deps, bool mergeExisting,
	const PbrPatcher* pbr, const vfs::AssetSource* assets)
{
	std::map<std::string, vfs::AssetDep> merged;
	if (mergeExisting) {
		if (auto old = readWorldLodDeps(out, world)) {
			for (auto& d : old->deps) {
				// Drop orphaned entries from earlier builds whose stamp is already stale on disk
				// (any live changed dependency is re-recorded in `deps` by the current run).
				if (assets) {
					const uint64_t now = d.copies ? assets->copiesStamp(d.path) : assets->stamp(d.path);
					if (now != d.stamp)
						continue;
				}
				merged.emplace(d.path, std::move(d));
			}
		}
	}
	for (const auto& d : deps) {
		auto it = merged.find(d.path);
		if (it == merged.end()) {
			merged.emplace(d.path, d);
		} else if (d.copies) {
			it->second.stamp = d.stamp;
			it->second.copies = true;
		} else if (it->second.copies) {
			// Existing entry tracks copiesStamp ('C'); never overwrite its stamp with stamp() ('S').
			if (assets)
				it->second.stamp = assets->copiesStamp(d.path);
		} else {
			it->second.stamp = d.stamp;
		}
	}
	std::vector<vfs::AssetDep> sorted;
	sorted.reserve(merged.size());
	for (const auto& [_, d] : merged)
		if (!d.path.empty() && d.path.find_first_of("\r\n") == std::string::npos)
			sorted.push_back(d);
	std::string text = std::format("{}\n", kDepsHeader);
	if (pbr)
		text += pbrRecordLine({pbrState(sorted, pbr), pbrOutcome(sorted, pbr)});
	for (const auto& d : sorted)
		std::format_to(std::back_inserter(text), "{} {:016x} {}\n", d.copies ? 'C' : 'S', d.stamp, d.path);
	replaceFile(pathBelow(out, depsPath(world)), text);
}

std::string treeListPath(std::string_view world, SeasonId season)
{
	return std::format("meshes\\terrain\\{}\\trees\\{}{}.lst", vfs::normalizePath(world), world, seasonFileSuffix(season));
}

WorldLodStats buildWorldLod(const WorldLodInputs& in, const WorldLodConfig& cfg, const std::function<void(const std::string&)>& log)
{
	const auto tStart = std::chrono::steady_clock::now();
	WorldLodStats stats;
	std::mutex logMutex;
	auto say = [&](const std::string& s) {
		if (log) {
			std::lock_guard lock(logMutex);
			log(s);
		}
	};
	const auto& model = *in.model;
	const auto wit = model.worlds.find(in.worldId);
	if (wit == model.worlds.end())
		throw std::runtime_error("buildWorldLod: unknown worldspace");
	const world::Worldspace* world = &wit->second;
	const auto merged = mergedChildren(model, in.worldId);
	if (in.season == SeasonId::Default) {
		for (auto& m : merged) {
			if (m.droppedOutliers > 0)
				say(std::format("{}: merged child {} ({}/{} twins, {} cells, {} stray refs outside city skipped)",
					world->editorId, m.world->editorId, m.twins, m.candidates, m.cells.size(), m.droppedOutliers));
			else
				say(std::format("{}: merged child {} ({}/{} twins, {} cells)",
					world->editorId, m.world->editorId, m.twins, m.candidates, m.cells.size()));
		}
	}
	// Dynamic / animated / quest-switched refs: written to lodlite\<world>[.<SUF>].dynamic and omitted from
	// static BTO chunks + MidRing so animated or toggled objects never draw a frozen duplicate.
	DynamicSelection dynamicSel;
	if (in.dynamicModels) {
		try {
			dynamicSel = collectDynamicRefs(model, *world, merged, in.lodModels, *in.dynamicModels, *in.assets, in.winterSnow);
		} catch (const std::exception& e) {
			throw std::runtime_error(std::format("dynamic LOD scan ({}): {}", world->editorId, e.what()));
		}
	}
	const std::unordered_set<uint32_t>* dynExcl = dynamicSel.staticExclusions.empty() ? nullptr : &dynamicSel.staticExclusions;
	// Refs drawn in -LargeRef shapes: the mid ring's, or the engine's large refs.
	const std::unordered_set<uint32_t> ring = cfg.largeRefs == LargeRefMode::Ring ? ringRefs(model, *world, dynExcl) : std::unordered_set<uint32_t>{};
	const std::unordered_set<uint32_t>& large = largeRefSet(cfg.largeRefs, *world, ring);
	// Defer clearing lodlite\<world>.inputs until we actually begin modifying outputs on disk,
	// so skipping a no-op recheck does not wipe the build record and force a rebuild next launch.
	bool inputsCleared = false;
	auto clearInputsMark = [&] {
		if (!inputsCleared) {
			inputsCleared = true;
			std::error_code ec;
			fs::remove(pathBelow(in.out, inputsPath(world->editorId)), ec);
		}
	};

	// --- refs per chunk, every level at once
	auto t = std::chrono::steady_clock::now();
	std::map<ChunkKey, std::vector<ChunkRef>> buckets;
	std::map<std::string, float> treeScale;  // tree model -> largest ref scale (decides atlas membership)
	auto bucket = [&](const world::Worldspace* w, const ChildWorldLod* filter) {
		for (auto& [id, r] : w->refs) {
			if (filter && !filter->includes(r))
				continue;
			auto b = model.bases.find(r.base);
			if (b == model.bases.end() || !objectLodCandidate(b->second.kind))
				continue;
			const auto c = r.cell();
			if (!in.settings.covers(c))
				continue;  // outside the world's LOD tree: never drawn
			for (int level : cfg.levels)
				if (in.settings.hasLevel(level) && !(level >= 32 && b->second.kind == world::BaseKind::Tree)) {
					const auto k = in.settings.chunkOf(c, level);
					buckets[{level, k[0], k[1]}].push_back({id, &r, w});
				}
			if (b->second.kind == world::BaseKind::Tree && !b->second.model.empty() &&
				r.alwaysPresent() && !(w == world && r.isFullLod())) {
				float& s = treeScale[meshesPath(b->second.model)];
				s = std::max(s, r.scale);
			}
		}
	};
	bucket(world, nullptr);
	for (auto& m : merged)
		bucket(m.world, &m);
	// Stable order (FormKey: defining plugin + local ID): a load order change that only moves
	// plugins neither reorders a chunk's refs nor changes its hash.
	for (auto& [k, refs] : buckets)
		std::ranges::sort(refs, {}, [&](const ChunkRef& r) { return std::pair(model.formKeys.of(r.id), r.id); });
	stats.collectSeconds = secondsSince(t);
	stats.treeScale = treeScale;
	if (in.season == SeasonId::Default)
		say(std::format("{}: {} chunks over levels {}, {} tree models ({:.1f} s)", world->editorId, buckets.size(),
			[&] { std::string s; for (int l : cfg.levels) s += std::format("{}{}", s.empty() ? "" : "/", l); return s; }(), treeScale.size(), stats.collectSeconds));

	// --- tree impostors (GPU, one thread) and the world's atlas
	t = std::chrono::steady_clock::now();
	const bool reuseDefaultTreeAtlas = (in.season != SeasonId::Default && in.defaultTreeScale && treeScale == *in.defaultTreeScale);
	const SeasonId treeAtlasSeason = reuseDefaultTreeAtlas ? SeasonId::Default : in.season;
	std::optional<TreeAtlas> atlas;
	uint64_t atlasHash = 0;
	BillboardStyle style;
	style.diffuse = treeAtlasPath(world->editorId, 0, treeAtlasSeason);
	style.normal = style.diffuse.substr(0, style.diffuse.size() - 4) + "_n.dds";
	if (in.impostors) {
		std::vector<const TreeImpostor*> used;
		for (auto& [m, scale] : treeScale) {
			(void)in.assets->stamp(m);  // track tree mesh even if empty/removed or served from shared cache
			if (auto* imp = in.impostors->get(m)) {
				for (const auto& d : imp->deps)
					(void)in.assets->stamp(d);
				if (wantsBillboard(*imp, scale, cfg.treeRules))
					used.push_back(imp);
			}
		}
		stats.treeModels = treeScale.size();
		stats.atlasModels = used.size();
		atlas = TreeAtlas::pack(used);
		if (atlas->pageCount() > 0) {
			Fnv h;
			h.add(atlas->pageCount());
			for (uint32_t pi = 0; pi < atlas->pageCount(); ++pi) {
				h.add(atlas->width(pi)).add(atlas->height(pi));
				stats.atlasWidth = std::max(stats.atlasWidth, atlas->width(pi));
				stats.atlasHeight = std::max(stats.atlasHeight, atlas->height(pi));
			}
			for (auto* imp : used) {
				const auto p = atlas->page(*imp);
				h.add(p ? *p : UINT32_MAX).add(imp->key);
			}
			atlasHash = h.h;
			stats.atlasPages = atlas->pageCount();
		}
	}
	stats.treeSeconds = secondsSince(t);

	// --- chunks: hash inputs, rebuild what changed, in parallel
	t = std::chrono::steady_clock::now();
	const fs::path manifestFile = pathBelow(in.out, manifestPath(world->editorId, in.season));
	const Manifest old = loadManifest(manifestFile);
	const Manifest defaultManifest = in.season != SeasonId::Default
		? loadManifest(pathBelow(in.out, manifestPath(world->editorId, SeasonId::Default)))
		: Manifest{};
	// Levels this run builds; the chunks of the others stay as they are unless listed in pruneLevels.
	const auto buildsLevel = [&](int level) { return std::ranges::contains(cfg.levels, level); };
	const auto prunesLevel = [&](int level) { return std::ranges::contains(cfg.pruneLevels, level); };
	if (atlas) {
		std::error_code ec;
		if (reuseDefaultTreeAtlas) {
			// Remove any stale seasonal tree atlas files now that Default's atlas is reused.
			const std::string treePrefix = vfs::normalizePath(world->editorId) + lower(seasonFileSuffix(in.season));
			for (auto& e : fs::directory_iterator(pathBelow(in.out, "textures\\lodlite\\trees"), ec)) {
				const std::string name = lower(pathU8(e.path().filename()));
				if (name.starts_with(treePrefix + ".") || name.starts_with(treePrefix + "_n."))
					fs::remove(e.path(), ec);
			}
		} else {
			const fs::path atlasFile = pathBelow(in.out, style.diffuse);
			bool allPagesPresent = true;
			for (uint32_t pi = 0; pi < atlas->pageCount(); ++pi)
				if (!fs::exists(pathBelow(in.out, treeAtlasPagePath(style.diffuse, pi, false)), ec) ||
					!fs::exists(pathBelow(in.out, treeAtlasPagePath(style.diffuse, pi, true)), ec)) {
					allPagesPresent = false;
					break;
				}
			if (old.atlas != atlasHash || old.atlasPages != atlas->pageCount() || old.atlasReused || !allPagesPresent) {
				clearInputsMark();
				atlas->write(atlasFile, in.gpu);
				stats.atlasWritten = atlas->pageCount() > 0;
			}
		}
		const fs::path listFile = pathBelow(in.out, treeListPath(world->editorId, in.season));
		if (!fs::exists(listFile, ec)) {
			clearInputsMark();
			replaceFile(listFile, std::vector<uint8_t>(4, 0));
		}
	}
	// Tree atlas DDS pages are now on disk; drop raw card RGBA buffers and ViewBaker GPU
	// textures before the parallel chunk build (chunk building only reads card geometry/UVs).
	if (in.impostors)
		in.impostors->releaseImages();

	struct Job {
		ChunkKey key;
		const std::vector<ChunkRef>* refs;
		ManifestEntry result;
		bool rebuild = false;            // inputs changed, file missing or atlas slots gone
		bool copyFromDefault = false;    // seasonal chunk identical to Default: copy .bto without rebuilding
		std::set<AtlasKey> atlasKeys;    // what it takes from the object atlas (planned before the build)
		std::set<std::string> tilingSources;  // non-atlased source textures > 512px to mip-slice
		std::set<std::string> opaqueTilingSources;  // non-atlased opaque diffuse sources with low/zero alpha
		bool built = false;
		bool copied = false;
		size_t refCount = 0, trees = 0, vertices = 0, triangles = 0, clipped = 0;
		std::map<std::string, size_t> missing, missingTextures;
		size_t flatNormalShapes = 0;
		size_t standInCells = 0;
	};
	std::vector<Job> jobs;
	for (auto& [k, refs] : buckets)
		jobs.push_back({k, &refs});

	std::optional<WorldSeasonShare> localShare;
	if (!in.seasonShare)
		localShare.emplace(model, *in.assets, in.texGen, in.pbr, &cfg.autoLod, cfg.bakeLodTextures);
	WorldSeasonShare& share = in.seasonShare ? *in.seasonShare : *localShare;
	FullModelMaterials& materials = share.materials;
	MeshCache& meshes = share.meshes;
	const CoverIndex& covers = share.covers;
	std::optional<ParentLodStandIns> parentStandIns;
	std::optional<ParentTwins> parentTwins;
	if (!merged.empty()) {
		parentTwins.emplace(model, world);
		if (in.standIns)
			parentStandIns.emplace(model, world);
	}
	// File stamps, once per path: many refs share a LOD model (and across seasons of the same world).
	std::mutex& stampMutex = share.stampMutex;
	auto& stamps = share.stamps;
	const uint64_t autoLodKey = cfg.autoLod.key();
	auto stampOf = [&](const std::string& path) {
		{
			std::lock_guard lock(stampMutex);
			if (auto it = stamps.find(path); it != stamps.end())
				return it->second;
		}
		const uint64_t s = in.assets->stamp(path);
		std::lock_guard lock(stampMutex);
		return stamps.try_emplace(path, s).first->second;
	};
	// What dressing a LOD model reads besides the model files (FullModelMaterials::hashInputs), once per model.
	auto& dressInputs = share.dressInputs;
	auto dressInputsOf = [&](const std::string& lodModel) {
		{
			std::lock_guard lock(stampMutex);
			if (auto it = dressInputs.find(lodModel); it != dressInputs.end())
				return it->second;
		}
		Fnv d;
		if (const auto* lod = meshes.get(lodModel)) {
			materials.hashInputs(d, *lod);
			if (std::ranges::any_of(*lod, [](const nif::Mesh& m) { return m.material.textures[0].empty(); }))
				d.add(uint8_t{1});  // rebuild only chunks whose models had an untextured empty-diffuse part
			const bool hasBrokenTex = std::ranges::any_of(*lod, [&](const nif::Mesh& m) {
				for (const auto& t : {m.material.textures[0], m.material.textures[1]}) {
					const std::string p = texturesPath(t);
					if (!p.empty() && !p.starts_with(kLodliteTextures) && (!in.assets->stamp(p) || !meshes.isLoadableTexture(p)))
						return true;
				}
				return false;
			});
			if (hasBrokenTex)
				d.add(uint8_t{2});  // rebuild only chunks whose models had a missing or unloadable diffuse/normal texture
		}
		std::lock_guard lock(stampMutex);
		return dressInputs.try_emplace(lodModel, d.h).first->second;
	};
	// Non-zero when any non-atlased opaque shape of (lodModel, fullModel, swaps) uses a low-alpha
	// diffuse that needs an opaqueTilingLodTexturePath copy (rebuilds only chunks that use one).
	auto& opaqueTilingKeys = share.opaqueTilingKeys;
	auto opaqueTilingKeyOf = [&](const std::string& lodModel, const std::string& fullModel, std::span<const TextureSwap> swaps) {
		Fnv sh;
		for (const auto& s : swaps)
			sh.str(s.shape).str(s.diffuse).str(s.normal);
		const std::tuple<std::string, std::string, uint64_t> key{lower(lodModel), lower(fullModel), swaps.empty() ? 0 : sh.h};
		{
			std::lock_guard lock(stampMutex);
			if (auto it = opaqueTilingKeys.find(key); it != opaqueTilingKeys.end())
				return it->second;
		}
		uint64_t k = 0;
		if (const auto* parts = meshes.dressed(lodModel, fullModel, swaps))
			k = opaqueTilingModelKey(*parts, cfg.atlas.enabled, *in.assets, meshes);
		std::lock_guard lock(stampMutex);
		return opaqueTilingKeys.try_emplace(key, k).first->second;
	};
	const esp::FormKeys& keys = model.formKeys;
	// everyPbrModel: as earlier versions hashed it with PGLite active, which added every full model
	// whether PGLite changed it or not; chunks built then are kept (below), also when PGLite is gone
	// since and had changed none of their models.
	auto chunkHash = [&](const Job& j, bool everyPbrModel = false) {
		const int levelIdx = lodLevelIndex(j.key.level);
		Fnv h;
		h.add(kBuildVersion).add(j.key).add(cfg.rotation.order).add(cfg.rotation.sign).add(cfg.treeRules.minHeight);
		h.add(in.texGen ? in.texGen->fingerprint() : 0);
		bool trees = false;
		bool hasChild = false;
		std::vector<std::pair<int, int>> clipCells;  // cells whose terrain can clip a part of this chunk
		for (auto& [id, r, w] : *j.refs) {
			if (w != world)
				hasChild = true;
			const auto& base = model.bases.at(r->base);
			h.add(keys.of(id)).add(w == world).add(j.key.level == 4 && large.contains(id) && w == world).add(dynExcl && dynExcl->contains(id));
			h.add(keys.of(r->base)).add(r->pos).add(r->rot).add(r->scale).add(r->flags).add(r->startsDisabled).add(r->switchable);
			if (w == world && r->isFullLod())
				h.add(uint8_t{1});
			h.add(base.kind).str(base.model).str(base.lod[levelIdx]).add(static_cast<int>(covers.of(base, id, r->base, in.winterSnow)));
			if (levelIdx == 3)
				h.str(base.lod[2]);  // level 32 falls back to LOD 16 when no _lod_3/_lod_4 exists
			for (const auto& m : base.earlierModels)
				h.str(m);
			const auto swaps = textureSwaps(model, base);
			auto c = refLodModel(base, r->scale, j.key.level, in.lodModels, *in.assets, meshes, &cfg.autoLod, swaps);
			if (c) {
				const std::string path = meshesPath(c->path);
				h.str(path).add(stampOf(path)).add(dressInputsOf(c->path));
				if (const uint64_t opKey = opaqueTilingKeyOf(c->path, base.model, swaps))
					h.add(opKey);
				if (c->generated)  // simplified with these settings (budgets, errors)
					h.add(autoLodKey).add(c->brokenLodFallback);
				if (in.terrain && w == world)  // clipped against the terrain wherever its parts reach
					addClipCells(clipCells, *in.terrain, r->pos, meshes.reach(c->path) * r->scale);
				if (!base.model.empty()) {  // its textures and vertex colours dress the LOD model
					h.add(stampOf(meshesPath(base.model)));
					if (in.pbr || everyPbrModel)  // and PGLite's configs change those textures without touching the file
						if (const uint64_t k = everyPbrModel ? materials.fullModelKey(base.model) : materials.pbrModelKey(base.model))
							h.add(k);
					if (!base.alternates.empty())  // and so do its alternate textures (none: hash as before)
						h.add(materials.swapsKey(base.model, swaps));
				}
			}
			else if (base.kind == world::BaseKind::Tree && in.impostors) {
				const TreeImpostor* imp = in.impostors->find(base.model);
				h.add(imp ? imp->key : 0);
				trees = true;
			}
		}
		if (hasChild)
			h.add(uint32_t{4});  // bumped when ParentTwins / ParentLodStandIns / child-world / stand-in rules change (rebuilds only city chunks)
		if (trees)
			h.add(atlasHash).add(kTreeBillboardVersion);
		if (!clipCells.empty()) {
			std::ranges::sort(clipCells);
			const auto [dupFirst, dupLast] = std::ranges::unique(clipCells);
			clipCells.erase(dupFirst, dupLast);
			for (const auto& [cx, cy] : clipCells)
				h.add(cx).add(cy).add(in.terrain->cellHash(cx, cy));
			const auto& b = in.terrain->cellBounds();
			h.add(in.terrain->cellHash(b[2] + 1, b[3] + 1));  // every cell outside the bounds (the world's default water)
		}
		return h.h;
	};

	ObjectAtlas objectAtlas(in.out, world->editorId, cfg.atlas, *in.assets);
	const bool slotIdsValid = old.objectAtlas == objectAtlas.generation();
	// The atlas slots a manifest line points into are all still there (ids are never reused within a
	// generation; after a reset the old ids mean nothing).
	auto slotsLive = [&](const ManifestEntry& e) {
		return e.slots.empty() || (slotIdsValid && std::ranges::all_of(e.slots, [&](uint32_t id) { return objectAtlas.live(id); }));
	};
	auto chunkFile = [&](const ChunkKey& k) { return pathBelow(in.out, objectChunkPath(world->editorId, k.level, k.x, k.y, in.season)); };
	auto defaultChunkFile = [&](const ChunkKey& k) { return pathBelow(in.out, objectChunkPath(world->editorId, k.level, k.x, k.y, SeasonId::Default)); };
	auto request = [&](const Job& j, const ObjectAtlas* objects, const std::unordered_set<std::string>* tiling = nullptr,
		const std::unordered_set<std::string>* opaqueTiling = nullptr, const std::unordered_set<std::string>* generated = nullptr) {
		ChunkRequest req{&model, world, merged, in.lodModels, in.assets, j.key.level, j.key.x, j.key.y, cfg.rotation, j.refs, in.terrain, &covers};
		req.twins = parentTwins ? &*parentTwins : nullptr;
		req.atlas = objects;
		req.largeRefs = &large;
		req.autoLod = &cfg.autoLod;
		req.dynamicRefs = dynExcl;
		req.tilingTextures = tiling;
		req.opaqueTilingTextures = opaqueTiling;
		req.generatedTextures = generated;
		req.winterSnow = in.winterSnow;
		return req;
	};
	stats.threads = threadCount(cfg.threads);
	// fn on each job of the list; progress every 100 chunks.
	const std::string progressPrefix = in.season == SeasonId::Default ? std::string("  ") : std::format("  {} ", seasonSuffix(in.season));
	auto parallel = [&](const std::vector<Job*>& list, const std::function<void(Job&)>& fn, bool progress) {
		std::atomic<size_t> done{0};
		parallelFor(list.size(), stats.threads, [&](size_t n) {
			fn(*list[n]);
			if (const size_t d = ++done; progress && d % 100 == 0)
				say(std::format("{}{}/{} chunks", progressPrefix, d, list.size()));
		});
	};
	auto toBuild = [&] {
		std::vector<Job*> r;
		for (auto& j : jobs)
			if (j.rebuild)
				r.push_back(&j);
		return r;
	};

	// 1. What changed: the input hash, the file, the atlas slots the chunk's UVs point into.
	const bool defaultSlotIdsValid = in.season != SeasonId::Default && defaultManifest.objectAtlas == objectAtlas.generation();
	auto defaultSlotsLive = [&](const ManifestEntry& e) {
		return e.slots.empty() || (defaultSlotIdsValid && std::ranges::all_of(e.slots, [&](uint32_t id) { return objectAtlas.live(id); }));
	};
	{
		std::vector<Job*> all;
		for (auto& j : jobs)
			all.push_back(&j);
		parallel(all, [&](Job& j) {
			j.result.hash = chunkHash(j);
			std::error_code ec;
			const auto o = old.chunks.find(j.key);
			const bool same = o != old.chunks.end() && (o->second.hash == j.result.hash || o->second.hash == chunkHash(j, true)) &&
				(o->second.empty || fs::exists(chunkFile(j.key), ec)) && slotsLive(o->second);
			if (same) {
				const uint64_t hash = j.result.hash;
				j.result = o->second;
				j.result.hash = hash;
				return;
			}
			// Seasonal fast path: if this chunk's hash is identical to Default's built chunk (and
			// tree billboards either are absent or share Default's tree atlas), copy Default's .bto
			// directly instead of rebuilding.
			if (in.season != SeasonId::Default) {
				const auto dit = defaultManifest.chunks.find(j.key);
				if (dit != defaultManifest.chunks.end() && dit->second.hash == j.result.hash &&
					dit->second.textures.has_value() && defaultSlotsLive(dit->second) &&
					(!dit->second.trees || (reuseDefaultTreeAtlas && defaultManifest.atlas == atlasHash)) &&
					(dit->second.empty || fs::exists(defaultChunkFile(j.key), ec))) {
					j.result = dit->second;
					j.copyFromDefault = true;
					return;
				}
			}
			j.rebuild = true;
		}, false);
	}
	// 2. What the chunks to build take from the atlas, and the generated textures they point at
	// (dressing their LOD models here lists the PBR and TexGen textures to write). Kept chunks whose
	// manifest line does not list those textures yet are dressed too.
	std::set<std::string> plannedTextures;
	std::set<std::string> plannedTilingSources;
	std::set<std::string> plannedOpaqueTilingSources;
	{
		std::vector<Job*> plan = toBuild();
		for (auto& j : jobs)
			if (!j.rebuild && !j.copyFromDefault && !j.result.textures)
				plan.push_back(&j);
		parallel(plan, [&](Job& j) {
			ChunkPlan p = planChunk(request(j, nullptr), meshes, cfg.atlas.enabled);
			if (cfg.atlas.enabled)
				j.atlasKeys = std::move(p.atlasKeys);
			j.result.textures = std::move(p.textures);
			j.tilingSources = std::move(p.tilingSources);
			j.opaqueTilingSources = std::move(p.opaqueTilingSources);
		}, false);
		for (const Job* j : plan) {
			plannedTextures.insert(j->result.textures->begin(), j->result.textures->end());
			plannedTilingSources.insert(j->tilingSources.begin(), j->tilingSources.end());
			plannedOpaqueTilingSources.insert(j->opaqueTilingSources.begin(), j->opaqueTilingSources.end());
		}
	}

	// 3. LOD copies of the PBR albedo those chunks use (and of every source earlier runs listed,
	// re-checked for changes), stitched TexGen textures, mip-sliced <= 512px tiling textures, and
	// alpha=255 copies for opaque tiling diffuses whose source has low/zero alpha.
	// (Those no chunk points at any more go after every world is built: removeUnusedLodTextures.)
	auto tPhase = std::chrono::steady_clock::now();
	const PbrLodTone pbrTone = in.pbrTone ? *in.pbrTone : detectPbrLodTone(*in.assets);
	stats.pbrTextures = writePbrLodTextures(materials.pbrSources(&plannedTextures), *in.assets, in.out, in.gpu, stats.threads, pbrTone);
	if (in.texGen)
		stats.texGenTextures = writeTexGenTextures(materials.texGenTextures(&plannedTextures), *in.texGen, *in.assets, in.out, in.gpu, pbrTone);
	if (cfg.bakeLodTextures)
		stats.bakedTextures = writeBakedLodTextures(materials.bakedSources(&plannedTextures), model, *in.lodModels, *in.assets, in.pbr, in.out, in.gpu,
			stats.threads, pbrTone, in.bakedPairs, in.rawAssets);
	stats.tilingTextures = writeTilingLodTextures(plannedTilingSources, *in.assets, in.out, in.gpu, stats.threads);
	stats.opaqueTilingTextures = writeOpaqueTilingLodTextures(plannedOpaqueTilingSources, *in.assets, in.out, in.gpu, stats.threads, pbrTone);
	std::unordered_set<std::string> generatedReady = stats.pbrTextures.ready;
	generatedReady.insert(stats.texGenTextures.ready.begin(), stats.texGenTextures.ready.end());
	generatedReady.insert(stats.bakedTextures.ready.begin(), stats.bakedTextures.ready.end());
	writeFlatNormalTexture(in.out);
	stats.textureSeconds = secondsSince(tPhase);

	// 4. A slot for every texture set in use: the kept chunks', sibling seasons', and the ones planned.
	tPhase = std::chrono::steady_clock::now();
	{
		std::set<AtlasKey> used;
		for (auto& j : jobs)
			if (j.rebuild)
				used.insert(j.atlasKeys.begin(), j.atlasKeys.end());
			else
				for (uint32_t id : j.result.slots)
					if (const AtlasKey* key = objectAtlas.keyOf(id))
						used.insert(*key);
		// Chunks of the levels this run skips keep their slots: their files point into them. (A slot
		// whose source changed size still moves; the manifest step below marks such a chunk stale.)
		if (slotIdsValid)
			for (auto& [k, e] : old.chunks)
				if (!buildsLevel(k.level) && !prunesLevel(k.level))
					for (uint32_t id : e.slots)
						if (const AtlasKey* key = objectAtlas.keyOf(id))
							used.insert(*key);
		// Preserve ObjectAtlas slots still referenced by sibling seasons of this world (Default +
		// active seasonal passes) so building one season never frees another season's slots.
		auto preserveSeason = [&](SeasonId sib) {
			if (sib == in.season)
				return;
			const Manifest sm = (sib == SeasonId::Default && in.season != SeasonId::Default)
				? defaultManifest
				: loadManifest(pathBelow(in.out, manifestPath(world->editorId, sib)));
			if (sm.objectAtlas != objectAtlas.generation())
				return;
			for (const auto& [k, e] : sm.chunks)
				for (uint32_t id : e.slots)
					if (const AtlasKey* key = objectAtlas.keyOf(id))
						used.insert(*key);
		};
		preserveSeason(SeasonId::Default);
		for (SeasonId sib : in.activeSeasons)
			preserveSeason(sib);
		const std::set<uint32_t> gone = objectAtlas.update(used);
		for (auto& j : jobs)  // a source that changed size moved its slot
			if (!j.rebuild && std::ranges::any_of(j.result.slots, [&](uint32_t id) { return gone.contains(id); })) {
				j.rebuild = true;
				j.copyFromDefault = false;
			}
	}
	stats.atlasSeconds = secondsSince(tPhase);

	// 5. Build what changed (and fast-copy seasonal chunks identical to Default).
	{
		std::vector<Job*> copyJobs;
		for (auto& j : jobs)
			if (j.copyFromDefault)
				copyJobs.push_back(&j);
		if (!copyJobs.empty()) {
			clearInputsMark();
			parallel(copyJobs, [&](Job& j) {
				std::error_code ec;
				if (j.result.empty) {
					fs::remove(chunkFile(j.key), ec);
				} else {
					replaceFile(chunkFile(j.key), readFile(defaultChunkFile(j.key)));
				}
				if (j.key.level == 4) {
					if (parentStandIns)
						j.standInCells = copyStandInModelsFromDefault(in.out, world->editorId, j.key.x, j.key.y, in.season);
					else
						removeStandInModels(in.out, world->editorId, j.key.x, j.key.y, in.season);
				}
				j.copied = true;
			}, false);
		}
	}
	auto runJob = [&](Job& j) {
		const fs::path file = chunkFile(j.key);
		std::error_code ec;
		ManifestEntry fresh{j.result.hash};
		fresh.textures = std::move(j.result.textures);  // planned in step 2
		j.result = std::move(fresh);
		ChunkStats st;
		auto shapes = buildObjectChunk(request(j, &objectAtlas, &stats.tilingTextures.ready, &stats.opaqueTilingTextures.ready, &generatedReady), meshes, &st);
		j.result.slots.assign(st.atlasSlots.begin(), st.atlasSlots.end());
		const bool standIns = j.key.level == 4 && parentStandIns;
		std::vector<nif::LodShape> childShapes;
		if (standIns)
			childShapes = childWorldGeometry(shapes, st, world, *parentStandIns);
		j.result.trees = false;
		if (atlas && in.impostors) {
			const TreeDetail detail = j.key.level == 4 ? TreeDetail::Near : TreeDetail::Far;
			j.trees = appendBillboards(shapes, st.trees, *in.impostors, *atlas, style, cfg.treeRules, detail).trees;
			size_t standInTrees = 0;
			if (standIns)
				standInTrees = appendBillboards(childShapes, childWorldTrees(st, world, *parentStandIns), *in.impostors, *atlas, style, cfg.treeRules,
					TreeDetail::Near).trees;
			j.result.trees = j.trees + standInTrees > 0;
		}
		if (standIns)
			j.standInCells = writeStandInModels(in.out, world->editorId, j.key.x, j.key.y, childShapes, in.season);
		else if (j.key.level == 4)
			removeStandInModels(in.out, world->editorId, j.key.x, j.key.y, in.season);
		j.built = true;
		j.refCount = st.refs;
		j.clipped = st.clippedTriangles;
		j.missing = std::move(st.missingModels);
		j.missingTextures = std::move(st.missingTextures);
		j.flatNormalShapes = st.flatNormalShapes;
		if (shapes.empty()) {
			j.result.empty = true;
			fs::remove(file, ec);
			return;
		}
		for (auto& s : shapes) {
			j.vertices += s.positions.size();
			j.triangles += s.triangles.size();
		}
		replaceFile(file, nif::writeObjectLod(shapes, chunkCorner(j.key.x, j.key.y), chunkScale(j.key.level), chunkSegmentCount(j.key.level)));
	};

	const auto buildJobs = toBuild();
	if (!buildJobs.empty())
		clearInputsMark();
	parallel(buildJobs, runJob, true);

	// 6. Atlas pages that gained or changed slots.
	tPhase = std::chrono::steady_clock::now();
	objectAtlas.write(in.gpu, stats.threads);
	stats.objectAtlas = objectAtlas.stats();
	stats.atlasSeconds += secondsSince(tPhase);

	// --- manifest, stats, files of chunks that are gone
	Manifest now;
	now.atlas = atlas ? atlasHash : old.atlas;  // no billboards this run: the atlas file is left as it was
	now.atlasPages = atlas ? atlas->pageCount() : old.atlasPages;
	now.atlasReused = atlas && reuseDefaultTreeAtlas;
	now.objectAtlas = objectAtlas.generation();
	for (auto& j : jobs) {
		now.chunks[j.key] = j.result;
		auto& ls = stats.levels[j.key.level];
		++ls.chunks;
		if (j.result.empty)
			++ls.empty;
		if (j.copied) {
			++ls.copied;
			stats.standInCells += j.standInCells;
			continue;
		}
		if (!j.built) {
			++ls.unchanged;
			continue;
		}
		++ls.built;
		ls.refs += j.refCount;
		ls.trees += j.trees;
		ls.vertices += j.vertices;
		ls.triangles += j.triangles;
		ls.clippedTriangles += j.clipped;
		for (auto& [m, n] : j.missing)
			stats.missingModels[m] += n;
		for (auto& [path, n] : j.missingTextures)
			stats.missingTextures[path] += n;
		stats.flatNormalShapes += j.flatNormalShapes;
		stats.standInCells += j.standInCells;
		if (j.result.empty && old.chunks.contains(j.key) && !old.chunks.at(j.key).empty)
			++ls.removed;
	}
	for (auto& [k, e] : old.chunks)
		if (!now.chunks.contains(k) && (buildsLevel(k.level) || prunesLevel(k.level))) {
			std::error_code ec;
			if (fs::remove(chunkFile(k), ec)) {
				clearInputsMark();
				++stats.levels[k.level].removed;
			}
			if (k.level == 4)
				removeStandInModels(in.out, world->editorId, k.x, k.y, in.season);
		}
	// Levels not built (and not pruned) in this run keep their manifest lines. A line whose atlas slots did not live
	// through this run (atlas reset, slot moved, freed by an older run), or whose billboards point into
	// a tree atlas this run repacked, loses its hash, so the next build of its level redoes it; until
	// then its file shows whatever took those slots or places. The reset
	// case needs the hash cleared: the manifest now names the new generation, so the old ids could
	// pass slotsLive next time.
	size_t stale = 0;  // this run's and earlier runs' (hash already 0)
	for (auto& [k, e] : old.chunks)
		if (!buildsLevel(k.level) && !prunesLevel(k.level)) {
			ManifestEntry& kept = now.chunks[k] = e;
			if (!slotsLive(e) || (atlas && e.trees && old.atlas != atlasHash))
				kept.hash = 0;
			stale += kept.hash == 0 && !kept.empty;
		}
	if (stale)
		say(std::format("{}: {} chunks of the levels this run skips are stale (their atlas slots or tree atlas changed); build those levels", world->editorId, stale));
	if (in.season == SeasonId::Default) {
		if (const auto skirts = meshes.groundBlendModels(); !skirts.empty()) {
			size_t shapes = 0;
			std::string names;
			for (auto& [m, n] : skirts) {
				shapes += n;
				names += std::format("{}{}", names.empty() ? "" : ", ", m.substr(m.find_last_of('\\') + 1));
			}
			say(std::format("{}: ground-blend skirts left out of LOD: {} shapes in {} models: {}", world->editorId, shapes, skirts.size(), names));
		}
	}
	// The cells the SKSE plugin gives a stand-in (the models are written with their chunks).
	const StandInList standIns = writeStandInList(in.out, world->editorId, in.season);
	stats.standInListCells = standIns.cells;
	stats.standInListWritten = standIns.written;
	if (in.season == SeasonId::Default)
		stats.standInPluginRemoved = removeStandInPlugin(in.out);
	// The refs the SKSE plugin draws in the large-ref grid, in place of their -LargeRef LOD.
	if (cfg.largeRefs == LargeRefMode::Ring)
		stats.ring = writeRingList(in.out, model, *world, ring, cfg.rotation, in.season, in.winterSnow);
	else
		stats.ringListRemoved = removeRingList(in.out, world->editorId, in.season);
	// Dynamic / animated / quest-switched / night-glow refs drawn by the SKSE plugin.
	if (in.dynamicModels)
		stats.dynamic = writeDynamicList(in.out, model, world->editorId, dynamicSel, cfg.rotation, in.season);
	else
		removeDynamicList(in.out, world->editorId, in.season);
	// Conservative TVDT occlusion data read by the SKSE plugin's CheckVisibility hook (season-invariant).
	if (in.buildOcclusion && in.season == SeasonId::Default) {
		if (in.terrain && TvdtLayout::of(in.settings)) {
			stats.occlusion = writeWorldTvdt(in.out, model, in.worldId, *in.terrain, in.settings, in.lodModels, *in.assets, meshes, in.impostors, cfg.rotation, stats.threads);
			if (stats.occlusion.written)
				clearInputsMark();
		} else {
			removeTvdtFile(in.out, world->editorId);
		}
		now.occlusionCells = static_cast<int64_t>(stats.occlusion.cells);
	} else {
		now.occlusionCells = 0;
	}
	saveManifest(manifestFile, now);
	stats.chunkSeconds = secondsSince(t) - stats.textureSeconds - stats.atlasSeconds;
	stats.totalSeconds = secondsSince(tStart);
	return stats;
}

}
