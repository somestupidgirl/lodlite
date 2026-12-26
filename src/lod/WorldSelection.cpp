#include "WorldSelection.h"
#include "util/Files.h"
#include "util/Text.h"

#include "ObjectChunk.h"

#include "util/Hash.h"
#include "world/Builder.h"

#include <format>
#include <fstream>
#include <map>
#include <set>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	constexpr std::string_view kHeader = "lodlite worlds 2";
	// A world keeps its own object LOD when at least this many of its level-4 chunks, and more than
	// half, lie over cells where nothing is placed. A few such chunks are common (scenery at the
	// edge of small worlds that DynDOLOD rebuilds too); Beyond Skyrim's BSHeartland has 643 of 646.
	constexpr size_t kLodOnlyChunks = 16;

	// meshes\terrain\<world>\objects\<world>.<level>.<x>.<y>.bto (the output is not in the asset index)
	struct ShippedChunk {
		int level = 0, x = 0, y = 0;
		std::string path, origin;
	};
	std::map<std::string, std::vector<ShippedChunk>> shippedObjectLod(const vfs::AssetSource& assets)
	{
		std::map<std::string, std::vector<ShippedChunk>> out;
		assets.listFiles("meshes\\terrain", [&](const std::string& p) {
			const std::string lp = lower(p);
			if (!lp.ends_with(".bto") || lp.find("\\objects\\") == std::string::npos)
				return;
			const auto c = parseChunkFileName(pathU8(u8path(lp).filename()));
			if (!c)
				return;
			out[c->world].push_back({c->level, c->x, c->y, p, assets.origin(p)});
		});
		return out;
	}
}

LodWorldSelection lodWorlds(const world::WorldModel& model, const vfs::AssetSource& assets,
	std::span<const std::string> excludeWorlds)
{
	std::set<std::string> excluded;
	for (const auto& e : excludeWorlds)
		if (auto lo = lower(e); !lo.empty())
			excluded.insert(std::move(lo));
	const auto shipped = shippedObjectLod(assets);
	// lodsettings\<world>.lod, by lower-case editor ID
	std::map<std::string, std::string> settings;
	assets.listFiles("lodsettings", [&](const std::string& p) {
		const fs::path f = u8path(p);
		if (lower(pathU8(f.extension())) == ".lod")
			settings.emplace(lower(pathU8(f.stem())), p);
	});
	std::map<uint32_t, const world::Worldspace*> byId;
	for (auto& [id, w] : model.worlds)
		byId.emplace(id, &w);

	LodWorldSelection sel;
	for (auto& [id, w] : byId) {
		const auto st = settings.find(lower(w->editorId));
		if (st == settings.end())
			continue;
		const std::string file = st->second;
		settings.erase(st);
		if (excluded.contains(lower(w->editorId))) {
			sel.skipped.push_back(std::format("{}: excluded by user setting", w->editorId));
			continue;
		}
		if (w->parent && (w->parentFlags & world::kParentUseLod)) {
			sel.skipped.push_back(std::format("{}: {} (uses its parent's LOD)", w->editorId, file));
			continue;
		}
		if (const auto s = shipped.find(lower(w->editorId)); s != shipped.end()) {
			std::set<std::array<int, 2>> cells;  // cells where a plugin places something
			for (auto& [rid, r] : w->refs)
				cells.insert(r.cell());
			for (auto& m : mergedChildren(model, id))
				for (auto& [rid, r] : m.world->refs)
					if (m.includes(r))
						cells.insert(r.cell());
			size_t chunks = 0, bare = 0;
			for (auto& c : s->second) {
				if (c.level != 4)
					continue;
				++chunks;
				bool placed = false;
				for (int i = 0; i < 4 && !placed; ++i)
					for (int j = 0; j < 4 && !placed; ++j)
						placed = cells.contains({c.x + i, c.y + j});
				bare += !placed;
			}
			const std::string from = s->second.front().origin;
			if (bare >= kLodOnlyChunks && bare * 2 > chunks) {
				sel.skipped.push_back(std::format("{}: keeps its own object LOD from {}: {} of its {} level-4 chunks lie over cells where no plugin places anything (LOD-only content)",
					w->editorId, from, bare, chunks));
				continue;
			}
			sel.notes.push_back(std::format("{}: replaces the object LOD from {} ({} level-4 chunks, {} over cells with nothing placed)", w->editorId, from, chunks, bare));
		}
		sel.worlds.push_back(w->editorId);
	}
	for (auto& [stem, file] : settings)
		sel.skipped.push_back(std::format("{}: no worldspace with this editor ID", file));
	return sel;
}

uint64_t lodWorldsKey(const vfs::AssetSource& assets, const std::vector<std::string>& plugins,
	std::optional<uint64_t> pluginsKey, std::span<const std::string> excludeWorlds)
{
	Fnv h;
	h.str(kHeader);
	if (pluginsKey) {
		h.add(*pluginsKey);
	} else {
		for (const auto& p : plugins)
			if (!world::isGeneratedLodPlugin(p))
				h.str(vfs::normalizePath(p)).add(assets.stamp(p));
	}
	h.add(assets.fingerprint({"lodsettings"}, {}));
	for (auto& [world, chunks] : shippedObjectLod(assets))
		for (auto& c : chunks)
			h.str(c.path).str(c.origin);
	if (!excludeWorlds.empty()) {
		std::set<std::string> excluded;
		for (const auto& e : excludeWorlds)
			if (auto lo = lower(e); !lo.empty())
				excluded.insert(std::move(lo));
		if (!excluded.empty()) {
			h.str("exclude");
			for (const auto& e : excluded)
				h.str(e);
		}
	}
	return h.h;
}

std::string lodWorldsPath() { return "lodlite\\worlds"; }
std::optional<std::vector<std::string>> cachedLodWorlds(const fs::path& out, uint64_t key)
{
	std::ifstream in(out / lodWorldsPath());
	std::string line;
	if (!std::getline(in, line) || line != std::format("{} {:016x}", kHeader, key))
		return std::nullopt;
	std::vector<std::string> worlds;
	while (std::getline(in, line))
		if (!line.empty())
			worlds.push_back(line);
	return worlds;
}

std::vector<std::string> previousLodWorlds(const fs::path& out)
{
	std::ifstream in(out / lodWorldsPath());
	std::string line;
	std::vector<std::string> worlds;
	if (!std::getline(in, line) || !line.starts_with(kHeader))
		return worlds;
	while (std::getline(in, line))
		if (!line.empty())
			worlds.push_back(line);
	return worlds;
}

void saveLodWorlds(const fs::path& out, uint64_t key, const std::vector<std::string>& worlds)
{
	std::string text = std::format("{} {:016x}\n", kHeader, key);
	for (auto& w : worlds)
		text += w + '\n';
	replaceFile(out / lodWorldsPath(), text);
}

}
