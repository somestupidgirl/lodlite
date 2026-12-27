#include "TerrainLod.h"

#include "ImageIo.h"
#include "TerrainMaterial.h"
#include "util/Files.h"
#include "util/Hash.h"
#include "util/Parallel.h"
#include "util/Text.h"
#include "util/Time.h"
#include "vfs/AssetSource.h"
#include "world/Terrain.h"
#include "world/TerrainLayers.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {

	// Bump when the tile mesh, its file or the bake gives something else for the same inputs.
	constexpr uint32_t kTerrainLodVersion = 3;  // 3: water-only tiles + explicit-cell water rule + WATER cull allpass

	struct Node {
		int level, x, y;
	};
	using NodeId = std::tuple<int, int, int>;  // level, x, y
	using Keys = std::map<NodeId, uint64_t>;

	TerrainBakeConfig bakeConfig(const TerrainLodConfig& cfg, const LodSettings& tree, int level)
	{
		TerrainBakeConfig b = cfg.bake;
		if (level > tree.minLevel)
			b.size = cfg.coarseSize;
		return b;
	}

	std::string keysPath(std::string_view world, std::string_view season)
	{
		return season.empty() ? std::format("lodlite\\{}.terrain", vfs::normalizePath(world)) : std::format("lodlite\\{}.{}.terrain", vfs::normalizePath(world), lower(season));
	}

	constexpr std::string_view kKeysHeader = "lodlite terrain 1";

	// The header, then "level x y key" per line (key 0: being built, so never current).
	Keys loadKeys(const fs::path& out, std::string_view world, std::string_view season = {})
	{
		Keys keys;
		std::ifstream in(pathBelow(out, keysPath(world, season)));
		if (std::string header; !std::getline(in, header) || header != kKeysHeader)
			return keys;
		int l = 0, x = 0, y = 0;
		uint64_t k = 0;
		while (in >> std::dec >> l >> x >> y >> std::hex >> k)
			keys[{l, x, y}] = k;
		return keys;
	}

	void writeKeys(const fs::path& out, std::string_view world, std::string_view season, const Keys& keys)
	{
		std::string text = std::format("{}\n", kKeysHeader);
		for (const auto& [id, k] : keys)
			text += std::format("{} {} {} {:016x}\n", std::get<0>(id), std::get<1>(id), std::get<2>(id), k);
		replaceFile(pathBelow(out, keysPath(world, season)), text);
	}

	// The mesh first: what the game reads, so a check finds a half-written node by it too.
	std::array<std::string, 3> nodeFiles(std::string_view world, const NodeId& n, std::string_view season = {})
	{
		const auto [l, x, y] = n;
		return {terrainTilePath(world, l, x, y, season), terrainTexturePath(world, l, x, y, false, season), terrainTexturePath(world, l, x, y, true, season)};
	}

	// dst as hard links to src (all below out), copies where a link cannot be made; false when a
	// file could not be put in place.
	bool linkFiles(const fs::path& out, const std::array<std::string, 3>& src, const std::array<std::string, 3>& dst)
	{
		for (size_t i = 0; i < src.size(); ++i) {
			const fs::path from = pathBelow(out, src[i]), to = pathBelow(out, dst[i]);
			std::error_code ec;
			fs::create_directories(to.parent_path(), ec);
			fs::remove(to, ec);
			fs::create_hard_link(from, to, ec);
			if (ec && !fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec))
				return false;
		}
		return true;
	}

	// <world>.<level>.<x>.<y>.btr (the default name; seasonal ones do not parse).
	std::optional<NodeId> parseTileName(std::string_view name, std::string_view world)
	{
		if (!name.ends_with(".btr"))
			return std::nullopt;
		name.remove_suffix(4);
		int v[3]{};
		for (int i = 2; i >= 0; --i) {
			const size_t dot = name.rfind('.');
			if (dot == std::string_view::npos)
				return std::nullopt;
			const char* end = name.data() + name.size();
			const auto [ptr, ec] = std::from_chars(name.data() + dot + 1, end, v[i]);
			if (ec != std::errc{} || ptr != end)
				return std::nullopt;
			name = name.substr(0, dot);
		}
		if (!iequals(name, world))
			return std::nullopt;
		return NodeId{v[0], v[1], v[2]};
	}

	bool present(const fs::path& out, const std::array<std::string, 3>& files)
	{
		std::error_code ec;
		return std::ranges::all_of(files, [&](const std::string& f) { return fs::exists(pathBelow(out, f), ec); });
	}

	size_t remove(const fs::path& out, const std::array<std::string, 3>& files)
	{
		std::error_code ec;
		size_t n = 0;
		for (const auto& f : files)
			n += fs::remove(pathBelow(out, f), ec) ? 1 : 0;
		return n;
	}

	uint64_t materialKey(const TerrainMaterial& m, const vfs::AssetSource& assets)
	{
		Fnv h;
		for (const std::string* p : {&m.diffuse, &m.normal, &m.ao})
			h.str(*p).add(p->empty() ? uint64_t{0} : assets.stamp(*p));
		return h.add(m.pbr).h;
	}

	// The tree's nodes over the cells with LAND or water, coarse levels last.
	std::vector<Node> landNodes(const world::Terrain& terrain, const LodSettings& tree)
	{
		std::vector<Node> nodes;
		const auto& b = terrain.cellBounds();
		if (b[0] > b[2])
			return nodes;
		for (int l = tree.minLevel; l <= tree.maxLevel; l *= 2) {
			const auto first = tree.chunkOf({b[0], b[1]}, l);
			for (int y = first[1]; y <= b[3]; y += l)
				for (int x = first[0]; x <= b[2]; x += l)
					if (tree.covers({x, y}) && (terrain.hasLand(x, y, l) || terrain.hasWater(x, y, l)))
						nodes.push_back({l, x, y});
		}
		return nodes;
	}

	// Per node: its inputs, as the header lists them.
	class NodeKeys {
	public:
		NodeKeys(const TerrainLodInputs& in, const TerrainLodConfig& cfg, const TerrainMaterial& fallback) : in_(in), cfg_(cfg)
		{
			Fnv h;
			h.add(terrainLodKey(cfg)).str(vfs::normalizePath(in.world)).add(in.tree.minLevel).add(in.tree.maxLevel);
			h.add(in.terrain.defaultHeight().value_or(0.0f)).add(in.terrain.defaultHeight().has_value());
			shared_ = h.add(materialKey(fallback, in.assets)).h;
			// Each landscape texture once: its files and their stamps.
			for (const auto& [k, c] : in.layers.cells())
				for (const auto& q : c.quadrants) {
					add(q.base, fallback);
					for (const auto& a : q.alpha)
						add(a.texture, fallback);
				}
		}

		uint64_t operator()(const Node& n) const
		{
			Fnv h;
			h.add(shared_).add(n.level).add(n.x).add(n.y);
			// Heights and water of the node and of the ring of cells the slope reads past its edge.
			const int ring = (terrainBakeMargin(n.level, bakeConfig(cfg_, in_.tree, n.level)) + world::Terrain::kGrid - 2) / (world::Terrain::kGrid - 1);
			for (int y = n.y - ring; y < n.y + n.level + ring; ++y)
				for (int x = n.x - ring; x < n.x + n.level + ring; ++x)
					h.add(in_.terrain.cellHash(x, y));
			std::vector<std::array<int, 3>> installed;  // level, x, y
			for (int y = n.y; y < n.y + n.level; ++y)
				for (int x = n.x; x < n.x + n.level; ++x) {
					if (const auto* c = in_.layers.cell(x, y)) {
						for (const auto& q : c->quadrants) {
							h.add(q.base).add(materials_.at(q.base));
							for (const auto& a : q.alpha)
								h.add(a.texture).add(materials_.at(a.texture)).add(a.order).add(a.opacity);
						}
						h.add(c->colors.size()).bytes(c->colors.data(), c->colors.size());
					} else if (!in_.terrain.hasLand(x, y)) {
						// The installed tiles the bake may take this cell from (TerrainBake: finest level first).
						for (int l = in_.tree.minLevel; l <= in_.tree.maxLevel; l *= 2) {
							const auto t = in_.tree.chunkOf({x, y}, l);
							installed.push_back({l, t[0], t[1]});
						}
					}
				}
			std::ranges::sort(installed);
			installed.erase(std::ranges::unique(installed).begin(), installed.end());
			for (const auto& [l, x, y] : installed)
				h.add(in_.assets.stamp(terrainTexturePath(in_.world, l, x, y))).add(in_.assets.stamp(terrainTexturePath(in_.world, l, x, y, true)));
			return h.h;
		}

	private:
		void add(uint32_t id, const TerrainMaterial& fallback)
		{
			if (!materials_.contains(id))
				materials_[id] = materialKey(resolveTerrainMaterial(in_.model, in_.assets, id, fallback).material, in_.assets);
		}

		const TerrainLodInputs& in_;
		const TerrainLodConfig& cfg_;
		uint64_t shared_ = 0;
		std::unordered_map<uint32_t, uint64_t> materials_;  // LTEX (0: default) -> materialKey
	};

}

uint64_t terrainLodKey(const TerrainLodConfig& cfg)
{
	Fnv h;
	h.add(kTerrainLodVersion).add(MESHOPTIMIZER_VERSION).add(kTerrainErrorPerLevel);
	h.add(cfg.mesh.resolution).add(cfg.mesh.skirtDepth).add(cfg.mesh.maxError.value_or(-1.0f));
	const auto& b = cfg.bake;
	h.add(b.size).add(cfg.coarseSize).add(b.repeatsPerCell).add(b.vertexColorStrength).add(b.normalStrength).add(b.pbrGamma).add(b.pbrScale).add(b.occlusionStrength);
	return h.str(cfg.defaultDiffuse).str(cfg.defaultNormal).h;
}

TerrainLodStats buildTerrainLod(const TerrainLodInputs& in, const fs::path& out, const TerrainLodConfig& cfg)
{
	const auto t0 = std::chrono::steady_clock::now();
	TerrainLodStats st;
	const auto fallback = defaultTerrainMaterial(in.assets, cfg.defaultDiffuse, cfg.defaultNormal);
	const auto nodes = landNodes(in.terrain, in.tree);
	const NodeKeys nodeKey(in, cfg, fallback);
	const bool seasonal = !in.season.empty();
	const Keys old = loadKeys(out, in.world, in.season);
	const Keys defaults = seasonal ? loadKeys(out, in.world) : Keys{};  // the default build's: nodes with the same key are linked
	{
		// Listed before anything is written, so an interrupted run's new files are still found and
		// removed later.
		Keys pending = old;
		for (const Node& n : nodes)
			pending.try_emplace({n.level, n.x, n.y}, 0);
		if (pending.size() != old.size())
			writeKeys(out, in.world, in.season, pending);
	}

	TerrainTextureCache textures(in.assets);
	const TerrainBakeInputs bake{in.layers, in.terrain, in.model, in.assets, in.tree, in.world, fallback, textures};
	std::vector<uint64_t> keys(nodes.size());  // 0: nothing written (no LAND after all)
	std::vector<uint8_t> built(nodes.size());  // 1: baked, 2: linked to the default build's files
	std::mutex statsMutex;
	parallelFor(nodes.size(), cfg.threads, [&](size_t i) {
		const Node& n = nodes[i];
		const NodeId id{n.level, n.x, n.y};
		const auto files = nodeFiles(in.world, id, in.season);
		const uint64_t key = nodeKey(n);
		if (const auto it = old.find(id); it != old.end() && it->second == key && present(out, files)) {
			keys[i] = key;
			return;
		}
		// No swapped land texture in the node: its key is the default build's, so are its files.
		if (const auto d = defaults.find(id); seasonal && d != defaults.end() && d->second == key) {
			const auto from = nodeFiles(in.world, id);
			if (present(out, from) && linkFiles(out, from, files)) {
				keys[i] = key;
				built[i] = 2;
				return;
			}
		}
		const auto tile = buildTerrainTile(in.terrain, n.level, n.x, n.y, cfg.mesh);
		TerrainBakeStats bs;
		const auto tex = tile ? bakeTerrainTextures(bake, n.level, n.x, n.y, bakeConfig(cfg, in.tree, n.level), &bs) : std::nullopt;
		if (!tex)
			return;
		replaceFile(pathBelow(out, files[1]), render::encodeDds(tex->diffuse, {.format = render::DdsFormat::BC1, .linearLightMips = true}));
		replaceFile(pathBelow(out, files[2]), render::encodeDds(tex->normal, {.format = render::DdsFormat::BC1}));
		replaceFile(pathBelow(out, files[0]), writeTerrainTile(*tile, in.world, n.level, n.x, n.y, in.season));
		keys[i] = key;
		built[i] = 1;
		std::lock_guard lock(statsMutex);
		st.bake += bs;
		st.levels[n.level].vertices += tile->positions.size();
	});

	Keys now;
	for (size_t i = 0; i < nodes.size(); ++i) {
		const Node& n = nodes[i];
		auto& ls = st.levels[n.level];
		if (!keys[i])
			continue;
		++ls.nodes;
		++(built[i] == 1 ? ls.built : built[i] == 2 ? ls.linked : ls.unchanged);
		now[{n.level, n.x, n.y}] = keys[i];
	}
	if (seasonal) {
		// The nodes left to the installed terrain LOD: the plugin asks for them by their seasonal
		// name too, so they get a copy, unless a mod ships the seasonal file itself.
		const std::string folder = "meshes\\terrain\\" + vfs::normalizePath(in.world);
		std::vector<NodeId> installed;
		in.assets.listFiles(folder, [&](const std::string& p) {
			if (p.size() > folder.size() + 1 && p.find('\\', folder.size() + 1) == std::string::npos)
				if (const auto id = parseTileName(std::string_view(p).substr(folder.size() + 1), in.world); id && !now.contains(*id))
					installed.push_back(*id);
		});
		for (const NodeId& id : installed) {
			const auto from = nodeFiles(in.world, id), to = nodeFiles(in.world, id, in.season);
			if (in.assets.stamp(to[0]))
				continue;  // a mod has this node's seasonal tile
			Fnv h;
			h.add(uint32_t{0x1257A11}).add(kTerrainLodVersion);  // "installed copy", not a node key
			for (const auto& f : from)
				h.str(f).add(in.assets.stamp(f));
			if (const auto it = old.find(id); it != old.end() && it->second == h.h && present(out, to)) {
				now[id] = h.h;
				++st.installedKept;
				continue;
			}
			std::array<std::optional<std::vector<uint8_t>>, 3> bytes;
			for (size_t k = 0; k < from.size(); ++k)
				bytes[k] = in.assets.read(from[k]);
			if (!bytes[0] || !bytes[1] || !bytes[2])
				continue;  // not a whole tile (no textures): nothing to copy
			for (size_t k = 0; k < to.size(); ++k)
				replaceFile(pathBelow(out, to[k]), *bytes[k]);
			now[id] = h.h;
			++st.installedCopies;
		}
	}
	for (const auto& [id, k] : old)
		if (!now.contains(id) && remove(out, nodeFiles(in.world, id, in.season)))
			++st.levels[std::get<0>(id)].removed;
	writeKeys(out, in.world, in.season, now);
	st.decodes = textures.decodes();
	st.unreadable = textures.unreadable();
	st.seconds = secondsSince(t0);
	return st;
}

size_t removeTerrainLod(const fs::path& out, std::string_view world, std::string_view season)
{
	size_t n = 0;
	for (const auto& [id, k] : loadKeys(out, world, season))
		n += remove(out, nodeFiles(world, id, season));
	std::error_code ec;
	return n + (fs::remove(pathBelow(out, keysPath(world, season)), ec) ? 1 : 0);
}

bool terrainLodPresent(const fs::path& out, std::string_view world, std::string_view season)
{
	for (const auto& [id, k] : loadKeys(out, world, season))
		if (!present(out, nodeFiles(world, id, season)))
			return false;
	return true;
}

}
