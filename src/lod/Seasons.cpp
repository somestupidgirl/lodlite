#include "Seasons.h"

#include "esp/Format.h"
#include "util/Files.h"
#include "util/Hash.h"
#include "util/Text.h"
#include "world/Builder.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <fstream>
#include <map>
#include <sstream>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	constexpr uint64_t kSeasonsKeyVersion = 1;
	constexpr std::string_view kSeasonsHashesHeader = "seasons 2";
	constexpr std::string_view kSosDllPath = "skse\\plugins\\po3_seasonsofskyrim.dll";
	constexpr std::string_view kSosIniPath = "skse\\plugins\\po3_seasonsofskyrim.ini";
	constexpr std::string_view kDefaultWorldspaces =
		"Tamriel|MarkarthWorld|RiftenWorld|SolitudeWorld|WhiterunWorld|DLC1HunterHQWorld|DLC2SolstheimWorld";

	constexpr std::array<std::string_view, 12> kMonthKeys{
		"morning star", "sun's dawn", "first seed", "rain's hand",
		"second seed", "mid year", "sun's height", "last seed",
		"hearthfire", "frost fall", "sun's dusk", "evening star"
	};
	constexpr std::array<uint32_t, 12> kDefaultMonthSeasons{
		1, 1, 2, 2, 2, 3, 3, 3, 4, 4, 4, 1
	};

	// Hardcoded model blacklist from SeasonsOfSkyrim SnowSwap.h.
	constexpr std::array<std::string_view, 7> kSnowModelBlacklist{
		"effects\\", "sky\\", "lod\\", "wetrocks", "dyndolod", "marker", "brazier"
	};

	std::string trim(std::string_view s)
	{
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
			s.remove_prefix(1);
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
			s.remove_suffix(1);
		return std::string(s);
	}

	std::string stripComment(std::string_view line)
	{
		if (const size_t p = line.find(';'); p != std::string_view::npos)
			line = line.substr(0, p);
		if (const size_t p = line.find('#'); p != std::string_view::npos)
			line = line.substr(0, p);
		return trim(line);
	}

	bool parseBool(std::string_view v, bool fallback)
	{
		const std::string l = lower(trim(v));
		if (l == "true" || l == "1" || l == "yes")
			return true;
		if (l == "false" || l == "0" || l == "no")
			return false;
		return fallback;
	}

	uint32_t parseU32(std::string_view v, uint32_t fallback)
	{
		const std::string t = trim(v);
		uint32_t out = 0;
		const auto [end, ec] = std::from_chars(t.data(), t.data() + t.size(), out);
		return (ec == std::errc{} && end == t.data() + t.size()) ? out : fallback;
	}

	bool containsCI(std::string_view hay, std::string_view needle)
	{
		if (needle.empty())
			return true;
		return lower(hay).find(lower(needle)) != std::string::npos;
	}

	std::string processModelPath(std::string_view model)
	{
		if (const size_t pos = model.rfind('\\'); pos != std::string_view::npos)
			model.remove_prefix(pos);
		return lower(model);
	}

	struct ParsedSosIni {
		uint32_t seasonType = 5;  // default kSeasonal
		std::array<uint32_t, 12> monthSeasons = kDefaultMonthSeasons;
		bool skipWinSwap = false;
		bool skipLandTextures = false;
		bool skipActivators = false;
		bool skipFurniture = false;
		bool skipMovableStatics = false;
		bool skipStatics = false;
		bool skipTrees = false;
		struct PerSeason {
			std::vector<std::string> worldspaces;
			bool hasWorldspaces = false;
			bool activators = true;
			bool furniture = true;
			bool movableStatics = true;
			bool statics = true;
			bool trees = true;
			bool flora = true;
			bool terrainLod = true;
			bool objectLod = true;
			bool treeLod = true;
		};
		std::array<PerSeason, 5> seasons;
	};

	void parseWorldspaceList(std::string_view v, std::vector<std::string>& out)
	{
		for (const auto& tok : splitTrimmed(v, '|'))
			if (!tok.empty())
				out.push_back(lower(tok));
	}

	ParsedSosIni parseSosIni(const std::optional<std::vector<uint8_t>>& bytes)
	{
		ParsedSosIni cfg;
		for (SeasonId s : kAllSeasons)
			parseWorldspaceList(kDefaultWorldspaces, cfg.seasons[static_cast<size_t>(s)].worldspaces);
		if (!bytes || bytes->empty())
			return cfg;

		std::string text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
		if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
			static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
			text.erase(0, 3);

		std::istringstream in(text);
		std::string section, line;
		while (std::getline(in, line)) {
			const std::string t = stripComment(line);
			if (t.empty())
				continue;
			if (t.front() == '[' && t.back() == ']') {
				section = lower(trim(std::string_view(t).substr(1, t.size() - 2)));
				continue;
			}
			const size_t eq = t.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string key = lower(trim(std::string_view(t).substr(0, eq)));
			const std::string val = trim(std::string_view(t).substr(eq + 1));

			if (section == "settings") {
				if (key == "season type") {
					cfg.seasonType = parseU32(val, cfg.seasonType);
				} else {
					for (size_t i = 0; i < kMonthKeys.size(); ++i)
						if (key == kMonthKeys[i])
							cfg.monthSeasons[i] = parseU32(val, cfg.monthSeasons[i]);
				}
				continue;
			}

			SeasonId sid = SeasonId::Default;
			if (section == "winter") sid = SeasonId::Winter;
			else if (section == "spring") sid = SeasonId::Spring;
			else if (section == "summer") sid = SeasonId::Summer;
			else if (section == "autumn") sid = SeasonId::Autumn;
			else continue;

			auto& ps = cfg.seasons[static_cast<size_t>(sid)];
			if (sid == SeasonId::Winter) {
				if (key == "ignore auto generated win formswap") { cfg.skipWinSwap = parseBool(val, cfg.skipWinSwap); continue; }
				if (key == "skip land textures") { cfg.skipLandTextures = parseBool(val, cfg.skipLandTextures); continue; }
				if (key == "skip activator") { cfg.skipActivators = parseBool(val, cfg.skipActivators); continue; }
				if (key == "skip furniture") { cfg.skipFurniture = parseBool(val, cfg.skipFurniture); continue; }
				if (key == "skip movable statics") { cfg.skipMovableStatics = parseBool(val, cfg.skipMovableStatics); continue; }
				if (key == "skip statics") { cfg.skipStatics = parseBool(val, cfg.skipStatics); continue; }
				if (key == "skip tree") { cfg.skipTrees = parseBool(val, cfg.skipTrees); continue; }
			}
			if (key == "worldspaces") {
				ps.worldspaces.clear();
				ps.hasWorldspaces = true;
				parseWorldspaceList(val, ps.worldspaces);
			} else if (key == "activators") ps.activators = parseBool(val, ps.activators);
			else if (key == "furniture") ps.furniture = parseBool(val, ps.furniture);
			else if (key == "movable statics") ps.movableStatics = parseBool(val, ps.movableStatics);
			else if (key == "statics") ps.statics = parseBool(val, ps.statics);
			else if (key == "trees") ps.trees = parseBool(val, ps.trees);
			else if (key == "flora") ps.flora = parseBool(val, ps.flora);
			else if (key == "terrain lod") ps.terrainLod = parseBool(val, ps.terrainLod);
			else if (key == "object lod") ps.objectLod = parseBool(val, ps.objectLod);
			else if (key == "tree lod") ps.treeLod = parseBool(val, ps.treeLod);
		}
		for (SeasonId s : kAllSeasons) {
			auto& ws = cfg.seasons[static_cast<size_t>(s)].worldspaces;
			std::ranges::sort(ws);
			ws.erase(std::ranges::unique(ws).begin(), ws.end());
		}
		return cfg;
	}

	uint64_t hashSosIni(const ParsedSosIni& cfg)
	{
		Fnv h;
		h.add(cfg.seasonType);
		for (uint32_t m : cfg.monthSeasons)
			h.add(m);
		h.add(cfg.skipWinSwap).add(cfg.skipLandTextures).add(cfg.skipActivators).add(cfg.skipFurniture)
			.add(cfg.skipMovableStatics).add(cfg.skipStatics).add(cfg.skipTrees);
		for (SeasonId s : kAllSeasons) {
			const auto& ps = cfg.seasons[static_cast<size_t>(s)];
			h.add(ps.activators).add(ps.furniture).add(ps.movableStatics).add(ps.statics).add(ps.trees).add(ps.flora)
				.add(ps.terrainLod).add(ps.objectLod).add(ps.treeLod).add(ps.worldspaces.size());
			for (const auto& w : ps.worldspaces)
				h.str(w);
		}
		return h.h;
	}

	enum class SeasonIniKind : uint8_t { Ignore, MainWin, Win, Spr, Sum, Aut, Snow };

	SeasonIniKind classifySeasonIni(std::string_view dataPath)
	{
		// Only files directly inside Data\Seasons\ ending in .ini.
		if (!dataPath.starts_with("seasons\\") || !dataPath.ends_with(".ini"))
			return SeasonIniKind::Ignore;
		const std::string_view rel = dataPath.substr(8);
		if (rel.find('\\') != std::string_view::npos)
			return SeasonIniKind::Ignore;
		const std::string_view stem = rel.substr(0, rel.size() - 4);
		if (stem == "serialization")
			return SeasonIniKind::Ignore;  // rewritten by Seasons of Skyrim on every save game
		if (stem == "mainformswap_win")
			return SeasonIniKind::MainWin;
		if (stem.ends_with("_snow") || stem.ends_with("_nosnow"))
			return SeasonIniKind::Snow;
		if (stem.find("mainformswap") != std::string_view::npos)
			return SeasonIniKind::Ignore;
		if (stem.ends_with("win"))
			return SeasonIniKind::Win;
		if (stem.ends_with("spr"))
			return SeasonIniKind::Spr;
		if (stem.ends_with("sum"))
			return SeasonIniKind::Sum;
		if (stem.ends_with("aut"))
			return SeasonIniKind::Aut;
		return SeasonIniKind::Ignore;
	}

	std::vector<std::string> listSeasonInis(const vfs::AssetSource& assets)
	{
		std::vector<std::string> files;
		assets.listFiles("seasons", [&](const std::string& p) {
			if (classifySeasonIni(p) != SeasonIniKind::Ignore)
				files.push_back(p);
		});
		std::ranges::sort(files);
		return files;
	}

	// Content-hashes only the semantically active lines of a Data\Seasons\*.ini file (ignoring
	// comments, blank lines, and whitespace differences) and collects its [Worldspaces] entries.
	uint64_t hashSeasonSwapIni(const std::vector<uint8_t>& bytes, std::vector<std::string>& outWorldspaces)
	{
		outWorldspaces.clear();
		std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
		if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
			static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
			text.erase(0, 3);
		std::istringstream in(text);
		std::string section, line;
		Fnv h;
		while (std::getline(in, line)) {
			const std::string t = stripComment(line);
			if (t.empty())
				continue;
			if (t.front() == '[' && t.back() == ']') {
				section = lower(trim(std::string_view(t).substr(1, t.size() - 2)));
				continue;
			}
			const std::string low = lower(t);
			if (section == "worldspaces" && low.find_first_of(" \t,") == std::string::npos)
				outWorldspaces.push_back(low);
			h.str(section).str(low);
		}
		std::ranges::sort(outWorldspaces);
		outWorldspaces.erase(std::ranges::unique(outWorldspaces).begin(), outWorldspaces.end());
		return h.h;
	}

	fs::path seasonsHashesPath(const fs::path& out)
	{
		return pathBelow(out, "lodlite\\seasons.hashes");
	}

	struct CachedSeasonFile {
		uint64_t stamp = 0;
		uint64_t content = 0;
		std::vector<std::string> worldspaces;
	};

	std::unordered_map<std::string, CachedSeasonFile> loadSeasonHashes(const fs::path& out)
	{
		std::unordered_map<std::string, CachedSeasonFile> map;
		std::ifstream in(seasonsHashesPath(out));
		std::string hdr;
		if (!std::getline(in, hdr) || hdr != kSeasonsHashesHeader)
			return map;
		std::string line;
		while (std::getline(in, line)) {
			std::istringstream s(line);
			uint64_t stamp = 0, content = 0;
			std::string wsToken;
			if (s >> std::hex >> stamp >> content >> wsToken) {
				std::string file;
				std::getline(s >> std::ws, file);
				if (!file.empty()) {
					CachedSeasonFile cf{stamp, content, {}};
					if (wsToken != "-") {
						for (const auto& tok : splitTrimmed(wsToken, ','))
							if (!tok.empty())
								cf.worldspaces.push_back(lower(tok));
					}
					map.emplace(std::move(file), std::move(cf));
				}
			}
		}
		return map;
	}

	SeasonId seasonOfIniKind(SeasonIniKind kind)
	{
		switch (kind) {
		case SeasonIniKind::MainWin:
		case SeasonIniKind::Win: return SeasonId::Winter;
		case SeasonIniKind::Spr: return SeasonId::Spring;
		case SeasonIniKind::Sum: return SeasonId::Summer;
		case SeasonIniKind::Aut: return SeasonId::Autumn;
		default: return SeasonId::Default;
		}
	}

	bool seasonActiveByCalendar(const ParsedSosIni& ini, SeasonId s)
	{
		const uint32_t target = static_cast<uint32_t>(s);
		if (ini.seasonType == 0)
			return false;
		if (ini.seasonType >= 1 && ini.seasonType <= 4)
			return ini.seasonType == target;
		if (ini.seasonType == 5)
			return std::ranges::any_of(ini.monthSeasons, [&](uint32_t m) { return m == target; });
		return false;
	}

	// Fast lookup tables built once while resolving Data\Seasons\*.ini entries.
	struct FormLookup {
		const world::WorldModel& model;
		const esp::LoadOrder& lo;
		std::unordered_map<std::string, size_t> pluginByName;
		std::unordered_map<std::string, uint32_t> baseByEdid;
		std::unordered_map<std::string, uint32_t> ltexByEdid;
		std::unordered_set<uint64_t> extraBaseKeys;
		std::unordered_set<uint64_t> extraBaseEdids;
		std::unordered_set<uint64_t> extraLtexKeys;
		std::unordered_set<uint64_t> extraLtexEdids;

		FormLookup(const world::WorldModel& m, const esp::LoadOrder& l) : model(m), lo(l)
		{
			for (size_t i = 0; i < lo.size(); ++i)
				pluginByName.emplace(lower(lo.entry(i).plugin.name()), i);
			baseByEdid.reserve(model.bases.size());
			for (const auto& [id, b] : model.bases)
				if (!b.editorId.empty())
					baseByEdid.try_emplace(lower(b.editorId), id);
			ltexByEdid.reserve(model.landTextureInfo.size());
			for (const auto& [id, lt] : model.landTextureInfo)
				if (!lt.editorId.empty())
					ltexByEdid.try_emplace(lower(lt.editorId), id);
		}

		uint32_t resolvePluginForm(std::string_view spec, bool isLtex, bool& skippedGenerated)
		{
			skippedGenerated = false;
			const std::string t = trim(spec);
			if (t.empty())
				return 0;
			if (const size_t tilde = t.find('~'); tilde != std::string::npos) {
				std::string idStr = trim(std::string_view(t).substr(0, tilde));
				const std::string plugin = lower(trim(std::string_view(t).substr(tilde + 1)));
				if (world::isGeneratedLodPlugin(plugin)) {
					skippedGenerated = true;
					return 0;
				}
				if (idStr.starts_with("0x") || idStr.starts_with("0X"))
					idStr.erase(0, 2);
				uint32_t local = 0;
				const auto [end, ec] = std::from_chars(idStr.data(), idStr.data() + idStr.size(), local, 16);
				if (ec != std::errc{} || end != idStr.data() + idStr.size() || !local)
					return 0;
				const auto pit = pluginByName.find(plugin);
				if (pit == pluginByName.end())
					return 0;
				const auto& entry = lo.entry(pit->second);
				const uint32_t masked = entry.plugin.isLight() ? (local & 0xFFFu) : (local & 0xFFFFFFu);
				const uint32_t id = entry.plugin.isLight()
					? (0xFE000000u | (uint32_t(entry.slot) << 12) | masked)
					: ((uint32_t(entry.slot) << 24) | masked);
				if (const uint64_t fk = model.formKeys.of(id)) {
					if (isLtex)
						extraLtexKeys.insert(fk);
					else
						extraBaseKeys.insert(fk);
				}
				return id;
			}
			const std::string edid = lower(t);
			const uint64_t eh = Fnv{}.str(edid).h;
			if (isLtex) {
				extraLtexEdids.insert(eh);
				const auto it = ltexByEdid.find(edid);
				return it == ltexByEdid.end() ? 0 : it->second;
			}
			extraBaseEdids.insert(eh);
			const auto it = baseByEdid.find(edid);
			return it == baseByEdid.end() ? 0 : it->second;
		}
	};

	void parseSwapIniInto(const std::vector<uint8_t>& bytes, SeasonConfig& sc, FormLookup& lookup,
		const ParsedSosIni* mainWinSkips)
	{
		std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
		if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
			static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
			text.erase(0, 3);
		std::istringstream in(text);
		std::string section, line;
		while (std::getline(in, line)) {
			const std::string t = stripComment(line);
			if (t.empty())
				continue;
			if (t.front() == '[' && t.back() == ']') {
				section = lower(trim(std::string_view(t).substr(1, t.size() - 2)));
				continue;
			}
			if (section == "worldspaces") {
				sc.validWorldspaces.insert(lower(t));
				continue;
			}
			std::unordered_map<uint32_t, uint32_t>* target = nullptr;
			bool isLtex = false;
			if (section == "landtextures") {
				if (mainWinSkips && mainWinSkips->skipLandTextures) continue;
				target = &sc.ltexSwaps;
				isLtex = true;
			} else if (section == "statics") {
				if (mainWinSkips && mainWinSkips->skipStatics) continue;
				target = &sc.statSwaps;
			} else if (section == "trees") {
				if (mainWinSkips && mainWinSkips->skipTrees) continue;
				target = &sc.treeSwaps;
			} else if (section == "activators") {
				if (mainWinSkips && mainWinSkips->skipActivators) continue;
				target = &sc.actiSwaps;
			} else if (section == "furniture") {
				if (mainWinSkips && mainWinSkips->skipFurniture) continue;
				target = &sc.furnSwaps;
			} else if (section == "movablestatics") {
				if (mainWinSkips && mainWinSkips->skipMovableStatics) continue;
				target = &sc.msttSwaps;
			} else if (section == "flora") {
				target = &sc.florSwaps;
			} else {
				continue;
			}

			const size_t pipe = t.find('|');
			if (pipe == std::string::npos)
				continue;
			bool skipA = false, skipB = false;
			const uint32_t orig = lookup.resolvePluginForm(std::string_view(t).substr(0, pipe), isLtex, skipA);
			const uint32_t swap = lookup.resolvePluginForm(std::string_view(t).substr(pipe + 1), isLtex, skipB);
			if (skipA || skipB || !orig || !swap || orig == swap)
				continue;
			if (isLtex) {
				if (lookup.model.landTextures.contains(orig) && lookup.model.landTextures.contains(swap))
					target->insert_or_assign(orig, swap);
			} else {
				if (lookup.model.bases.contains(orig) && lookup.model.bases.contains(swap))
					target->insert_or_assign(orig, swap);
			}
		}
	}

	void parseSnowIniInto(const std::vector<uint8_t>& bytes, std::unordered_set<uint32_t>& blacklist, FormLookup& lookup)
	{
		std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
		if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
			static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
			text.erase(0, 3);
		std::istringstream in(text);
		std::string section, line;
		while (std::getline(in, line)) {
			const std::string t = stripComment(line);
			if (t.empty())
				continue;
			if (t.front() == '[' && t.back() == ']') {
				section = lower(trim(std::string_view(t).substr(1, t.size() - 2)));
				continue;
			}
			if (section != "blacklist")
				continue;
			bool skip = false;
			if (const uint32_t id = lookup.resolvePluginForm(t, false, skip); id && !skip)
				blacklist.insert(id);
		}
	}

	// Helpers matching SeasonsOfSkyrim Util.h model::* for synthesizing MainFormSwap_WIN when absent.
	bool altContainsTexture(const world::WorldModel& model, const world::BaseObject& base, std::string_view needle)
	{
		for (const auto& alt : base.alternates) {
			const auto it = model.textureSets.find(alt.textureSet);
			if (it != model.textureSets.end() && containsCI(it->second.textures[0], needle))
				return true;
		}
		return false;
	}

	bool altOnlyContains(const world::WorldModel& model, const world::BaseObject& base,
		std::string_view a, std::string_view b, bool requireNonEmpty)
	{
		if (base.alternates.empty())
			return !requireNonEmpty;
		for (const auto& alt : base.alternates) {
			const auto it = model.textureSets.find(alt.textureSet);
			if (it == model.textureSets.end())
				return false;
			if (!containsCI(it->second.textures[0], a) && (b.empty() || !containsCI(it->second.textures[0], b)))
				return false;
		}
		return true;
	}

	// Exact port of SeasonsOfSkyrim FormSwapMap::get_snow_variants for when MainFormSwap_WIN.ini
	// has not yet been generated by launching the game once.
	void synthesizeWinterAutoSwaps(const world::WorldModel& model, const esp::LoadOrder& lo,
		const ParsedSosIni& ini, SeasonsData& data)
	{
		auto& win = data.seasons[static_cast<size_t>(SeasonId::Winter)];

		// 1. Land textures (FormSwapMap::GenerateLandTextureSnowVariant)
		if (!ini.skipLandTextures) {
			static constexpr std::array<std::string_view, 6> kLtexBlacklist{
				"snow", "ice", "winter", "frozen", "coast", "river"
			};
			constexpr uint32_t kLSnow01 = 0x0000089Bu;
			constexpr uint32_t kLSnow02 = 0x0006A1B1u;
			constexpr uint32_t kLGrassSnow01 = 0x00000894u;
			constexpr uint32_t kLGrassSnow01NoGrass = 0x0008B01Eu;
			constexpr uint32_t kLDirtSnowPath01 = 0x0001B082u;
			constexpr uint32_t kLSnowRocks01 = 0x0006A1AFu;
			constexpr uint32_t kLSnowRockswGrass = 0x000F871Fu;

			for (const auto& [id, info] : model.landTextureInfo) {
				if (!info.editorId.empty() && std::ranges::any_of(kLtexBlacklist, [&](std::string_view b) { return containsCI(info.editorId, b); }))
					continue;
				std::string matName;
				if (info.materialType) {
					if (const auto mit = model.materialTypes.find(info.materialType); mit != model.materialTypes.end())
						matName = lower(mit->second);
				}
				uint32_t target = 0;
				if (matName == "grass") {
					switch (id) {
					case 0x0001342Au:
					case 0x00024E46u:
					case 0x00024E30u:
					case 0x000A2741u:
						target = kLSnow01;
						break;
					case 0x000134B7u:
					case 0x000300E4u:
						target = kLSnow02;
						break;
					default:
						target = info.hasGrass ? kLGrassSnow01 : kLGrassSnow01NoGrass;
						break;
					}
				} else if (matName == "dirt") {
					switch (id) {
					case 0x00000C16u: target = kLSnow02; break;
					case 0x000B424Cu: target = kLDirtSnowPath01; break;
					default: target = kLSnow01; break;
					}
				} else if (matName == "stone" || matName == "stonebroken" || matName == "gravel") {
					switch (id) {
					case 0x0002C6C6u: target = kLSnowRocks01; break;
					case 0x0006DE8Bu: target = kLSnow01; break;
					default: target = info.hasGrass ? kLSnowRockswGrass : kLSnowRocks01; break;
					}
				} else if (matName == "snow" || matName == "ice" || matName == "sand" || matName == "mud") {
					continue;
				} else {
					target = kLSnow02;
				}
				if (target && target != id && model.landTextures.contains(target))
					win.ltexSwaps.try_emplace(id, target);
			}
		}

		// 2. Statics (FormSwapMap::get_snow_variants<TESObjectSTAT>)
		if (!ini.skipStatics) {
			static constexpr std::array<std::string_view, 3> kSnowStatBlacklist{"ice", "icicle", "frozen"};
			static constexpr std::array<std::string_view, 7> kStatBlacklist{
				"ice", "icicle", "frozen", "loadscreen", "interior", "inv", "dyndolod"
			};
			std::optional<uint16_t> sosPlugin;
			for (size_t i = 0; i < lo.size(); ++i)
				if (iequals(lo.entry(i).plugin.name(), "SnowOverSkyrim.esp")) {
					sosPlugin = static_cast<uint16_t>(i);
					break;
				}
			std::map<std::string, uint32_t> processedSnowStats;
			// Deterministic FormID order (mirrors TESDataHandler::GetFormArray order).
			std::vector<uint32_t> statIds;
			for (const auto& [id, b] : model.bases)
				if (b.kind == world::BaseKind::Static)
					statIds.push_back(id);
			std::ranges::sort(statIds);

			if (sosPlugin) {
				for (uint32_t id : statIds) {
					const auto& b = model.bases.at(id);
					if (b.plugin == *sosPlugin && !b.model.empty())
						processedSnowStats.try_emplace(processModelPath(b.model), id);
				}
			}
			for (uint32_t id : statIds) {
				const auto& b = model.bases.at(id);
				if (b.model.empty())
					continue;
				const bool hasSnowMat = b.material && data.snowMaterials.contains(b.material);
				if ((hasSnowMat && altOnlyContains(model, b, "snow", "mask", false)) ||
					altOnlyContains(model, b, "snow", "mask", true)) {
					if (std::ranges::any_of(kSnowStatBlacklist, [&](std::string_view s) { return containsCI(b.editorId, s); }))
						continue;
					processedSnowStats.try_emplace(processModelPath(b.model), id);
				}
			}
			for (const auto& [snowPath, snowId] : processedSnowStats) {
				for (uint32_t id : statIds) {
					if (id == snowId)
						continue;
					const auto& b = model.bases.at(id);
					if (b.material && data.snowMaterials.contains(b.material))
						continue;
					std::string path = lower(b.model);
					if (const size_t pos = path.rfind("moss"); pos != std::string::npos)
						path.erase(pos, 4);
					if (path.find(snowPath) == std::string::npos)
						continue;
					if (std::ranges::any_of(kStatBlacklist, [&](std::string_view s) { return containsCI(b.editorId, s); }))
						continue;
					win.statSwaps.try_emplace(id, snowId);
				}
			}
		}

		// 3. Trees (FormSwapMap::get_snow_variants<TESObjectTREE>)
		if (!ini.skipTrees) {
			std::vector<uint32_t> treeIds;
			for (const auto& [id, b] : model.bases)
				if (b.kind == world::BaseKind::Tree)
					treeIds.push_back(id);
			std::ranges::sort(treeIds);

			std::map<std::string, uint32_t> processedSnowTrees;
			for (uint32_t id : treeIds) {
				std::string path = model.bases.at(id).model;
				if (!containsCI(path, "Snow"))
					continue;
				// Match SeasonsOfSkyrim FormSwapMap::get_snow_variants<TESObjectTREE>:
				// ICONTAINS("Snow") followed by case-sensitive REPLACE_ALL("Snow", "").
				for (size_t pos = 0; (pos = path.find("Snow", pos)) != std::string::npos;)
					path.erase(pos, 4);
				processedSnowTrees.try_emplace(lower(path), id);
			}
			for (const auto& [path, snowId] : processedSnowTrees) {
				if (path.empty())
					continue;
				for (uint32_t id : treeIds) {
					if (id == snowId)
						continue;
					if (lower(model.bases.at(id).model).find(path) != std::string::npos)
						win.treeSwaps.try_emplace(id, snowId);
				}
			}
		}

		// 4. Activators, Furniture, MovableStatics (FormSwapMap::get_snow_variants_by_form)
		auto synthByForm = [&](world::BaseKind kind, std::unordered_map<uint32_t, uint32_t>& outMap) {
			static constexpr std::array<std::string_view, 3> kBlacklist{"blacksmith", "frozen", "marker"};
			std::vector<uint32_t> ids;
			for (const auto& [id, b] : model.bases)
				if (b.kind == kind)
					ids.push_back(id);
			std::ranges::sort(ids);

			std::map<std::string, uint32_t> processed;
			for (uint32_t id : ids) {
				const auto& b = model.bases.at(id);
				if (!b.model.empty() && altOnlyContains(model, b, "snow", "", true))
					processed.try_emplace(processModelPath(b.model), id);
			}
			for (const auto& [path, snowId] : processed) {
				for (uint32_t id : ids) {
					if (id == snowId)
						continue;
					const auto& b = model.bases.at(id);
					if (lower(b.model).find(path) == std::string::npos)
						continue;
					if (altContainsTexture(model, b, "snow") || altContainsTexture(model, b, "frozen"))
						continue;
					if (std::ranges::any_of(kBlacklist, [&](std::string_view s) { return containsCI(b.model, s); }))
						continue;
					outMap.try_emplace(id, snowId);
				}
			}
		};
		if (!ini.skipActivators) synthByForm(world::BaseKind::Activator, win.actiSwaps);
		if (!ini.skipFurniture) synthByForm(world::BaseKind::Furniture, win.furnSwaps);
		if (!ini.skipMovableStatics) synthByForm(world::BaseKind::MovableStatic, win.msttSwaps);
	}
}

std::string_view seasonSuffix(SeasonId s)
{
	switch (s) {
	case SeasonId::Winter: return "WIN";
	case SeasonId::Spring: return "SPR";
	case SeasonId::Summer: return "SUM";
	case SeasonId::Autumn: return "AUT";
	default: return "";
	}
}

std::string_view seasonName(SeasonId s)
{
	switch (s) {
	case SeasonId::Winter: return "Winter";
	case SeasonId::Spring: return "Spring";
	case SeasonId::Summer: return "Summer";
	case SeasonId::Autumn: return "Autumn";
	default: return "Default";
	}
}

std::string seasonFileSuffix(SeasonId s)
{
	const auto suf = seasonSuffix(s);
	return suf.empty() ? std::string{} : std::format(".{}", suf);
}

uint64_t SeasonsKeyResult::keyForWorld(std::string_view worldEditorId) const
{
	if (!enabled || !key)
		return 0;
	return affectedWorlds.contains(lower(worldEditorId)) ? key : uint64_t{0};
}

SeasonsKeyResult seasonsKeyWithCache(const vfs::AssetSource& assets, const fs::path& out, bool allowSeasons)
{
	SeasonsKeyResult res;
	const uint64_t dllStamp = assets.stamp(kSosDllPath);
	const uint64_t iniStamp = assets.stamp(kSosIniPath);
	res.detected = (dllStamp != 0 || iniStamp != 0);
	if (!res.detected || !allowSeasons)
		return res;

	const auto iniBytes = iniStamp ? assets.read(kSosIniPath) : std::nullopt;
	const ParsedSosIni parsedIni = parseSosIni(iniBytes);
	res.seasonType = parsedIni.seasonType;
	if (parsedIni.seasonType == 0)
		return res;

	res.enabled = true;
	auto seasonActive = [&](SeasonId s) {
		if (s == SeasonId::Default)
			return false;
		const auto& ps = parsedIni.seasons[static_cast<size_t>(s)];
		return seasonActiveByCalendar(parsedIni, s) && (ps.terrainLod || ps.objectLod);
	};
	for (SeasonId s : kAllSeasons) {
		if (seasonActive(s)) {
			const auto& ws = parsedIni.seasons[static_cast<size_t>(s)].worldspaces;
			res.affectedWorlds.insert(ws.begin(), ws.end());
		}
	}

	const auto cached = loadSeasonHashes(out);
	Fnv total;
	total.add(kSeasonsKeyVersion);

	// Hash normalized po3_SeasonsOfSkyrim.ini settings (so comment/timestamp churn does not rebuild).
	{
		const uint64_t iniHash = hashSosIni(parsedIni);
		total.str(kSosIniPath).add(iniHash);
		res.files.push_back({std::string(kSosIniPath), iniStamp, iniHash, {}});
		const auto it = cached.find(std::string(kSosIniPath));
		if (it == cached.end()) {
			res.cacheStale = true;
			res.changedFiles.push_back(std::string(kSosIniPath));
		} else {
			if (it->second.stamp != iniStamp)
				res.cacheStale = true;
			if (it->second.content != iniHash)
				res.changedFiles.push_back(std::string(kSosIniPath));
		}
	}

	const auto seasonFiles = listSeasonInis(assets);
	std::unordered_set<std::string> currentSet{std::string(kSosIniPath)};
	for (const auto& f : seasonFiles) {
		currentSet.insert(f);
		const uint64_t stamp = assets.stamp(f);
		uint64_t content = 0;
		std::vector<std::string> ws;
		const auto it = cached.find(f);
		if (it != cached.end() && it->second.stamp == stamp) {
			content = it->second.content;
			ws = it->second.worldspaces;
		} else {
			const auto bytes = assets.read(f);
			content = bytes ? hashSeasonSwapIni(*bytes, ws) : uint64_t{0};
			res.cacheStale = true;
			if (it == cached.end() || it->second.content != content)
				res.changedFiles.push_back(f);
		}
		if (seasonActive(seasonOfIniKind(classifySeasonIni(f))))
			res.affectedWorlds.insert(ws.begin(), ws.end());
		total.str(f).add(content);
		res.files.push_back({f, stamp, content, std::move(ws)});
	}
	for (const auto& [oldFile, _] : cached) {
		if (!currentSet.contains(oldFile)) {
			res.cacheStale = true;
			res.changedFiles.push_back(oldFile + " (removed)");
		}
	}
	res.key = total.h;
	return res;
}

void saveSeasonHashes(const fs::path& out, const SeasonsKeyResult& res)
{
	std::string text = std::format("{}\n", kSeasonsHashesHeader);
	for (const auto& f : res.files) {
		std::string ws;
		for (size_t i = 0; i < f.worldspaces.size(); ++i)
			ws += std::format("{}{}", i ? "," : "", f.worldspaces[i]);
		if (ws.empty())
			ws = "-";
		std::format_to(std::back_inserter(text), "{:016x} {:016x} {} {}\n", f.stamp, f.content, ws, f.file);
	}
	replaceFile(seasonsHashesPath(out), text);
}

bool SeasonConfig::hasAnySwaps() const
{
	return !ltexSwaps.empty() || !statSwaps.empty() || !treeSwaps.empty() ||
		!actiSwaps.empty() || !furnSwaps.empty() || !msttSwaps.empty() || !florSwaps.empty();
}

uint32_t SeasonConfig::swapBase(uint32_t baseId, world::BaseKind kind) const
{
	const std::unordered_map<uint32_t, uint32_t>* map = nullptr;
	switch (kind) {
	case world::BaseKind::Static:        if (swapStatics) map = &statSwaps; break;
	case world::BaseKind::Tree:          if (swapTrees) map = &treeSwaps; break;
	case world::BaseKind::Activator:     if (swapActivators) map = &actiSwaps; break;
	case world::BaseKind::Furniture:     if (swapFurniture) map = &furnSwaps; break;
	case world::BaseKind::MovableStatic: if (swapMovableStatics) map = &msttSwaps; break;
	case world::BaseKind::Flora:         if (swapFlora) map = &florSwaps; break;
	default: break;
	}
	if (!map || map->empty())
		return baseId;
	const auto it = map->find(baseId);
	return it == map->end() ? baseId : it->second;
}

bool SeasonsData::worldHasSeason(SeasonId s, std::string_view worldEditorId) const
{
	if (!enabled || s == SeasonId::Default)
		return false;
	const auto& sc = seasons[static_cast<size_t>(s)];
	if (!sc.activeByCalendar)
		return false;
	if (!sc.swapTerrainLod && !sc.swapObjectLod)
		return false;
	const bool hasEffect = sc.hasAnySwaps() || (s == SeasonId::Winter && winterSnowAvailable);
	if (!hasEffect)
		return false;
	return sc.validWorldspaces.contains(lower(worldEditorId));
}

std::vector<SeasonId> SeasonsData::activeSeasonsForWorld(std::string_view worldEditorId) const
{
	std::vector<SeasonId> out;
	if (!enabled)
		return out;
	for (SeasonId s : kAllSeasons)
		if (worldHasSeason(s, worldEditorId))
			out.push_back(s);
	return out;
}

bool SeasonsData::wantsWinterSnow(uint32_t refId, uint32_t baseId, const world::BaseObject& base,
	bool refWasSwapped, bool forObjectLod) const
{
	if (!winterSnowAvailable || refWasSwapped)
		return false;
	if (snowBlacklist.contains(refId) || snowBlacklist.contains(baseId))
		return false;
	if (forObjectLod) {
		if (base.kind != world::BaseKind::Static)
			return false;
	} else {
		if (base.kind != world::BaseKind::Static && base.kind != world::BaseKind::MovableStatic && base.kind != world::BaseKind::Container)
			return false;
	}
	if (base.model.empty())
		return false;
	if (base.flags & (esp::RecFlag::StatIsMarker | esp::RecFlag::StatHeadingMarker))
		return false;
	if (base.kind == world::BaseKind::Static) {
		if (base.snowObject)
			return false;
		if (base.flags & (esp::RecFlag::StatSkyObject | esp::RecFlag::StatHasTreeLod))
			return false;
		if (base.material && (snowMaterials.contains(base.material) || iceMaterials.contains(base.material)))
			return false;
	}
	const std::string m = lower(base.model);
	for (std::string_view bad : kSnowModelBlacklist)
		if (m.find(bad) != std::string::npos)
			return false;
	return true;
}

SeasonsData loadSeasonsData(const world::WorldModel& model, const esp::LoadOrder& lo,
	const vfs::AssetSource& assets, bool allowSeasons)
{
	SeasonsData data;
	if (!allowSeasons)
		return data;
	const bool detected = (assets.stamp(kSosDllPath) != 0 || assets.stamp(kSosIniPath) != 0);
	if (!detected)
		return data;

	const auto iniBytes = assets.read(kSosIniPath);
	const ParsedSosIni parsedIni = parseSosIni(iniBytes);
	data.seasonType = parsedIni.seasonType;
	if (parsedIni.seasonType == 0)
		return data;
	data.enabled = true;

	// Classify snow and ice MATO records (matches SeasonsOfSkyrim Cache::DataHolder::GetData).
	bool hasSosSnowMato = false;
	for (const auto& [id, mo] : model.materials) {
		if (containsCI(mo.editorId, "snow"))
			data.snowMaterials.insert(id);
		if (containsCI(mo.editorId, "ice"))
			data.iceMaterials.insert(id);
		if (iequals(mo.editorId, "SOS_WIN_SnowMaterialObjectSP") || iequals(mo.editorId, "SOS_WIN_SnowMaterialObjectMP"))
			hasSosSnowMato = true;
	}
	bool hasSosEsp = false;
	for (size_t i = 0; i < lo.size(); ++i)
		if (iequals(lo.entry(i).plugin.name(), "SnowOverSkyrim.esp"))
			hasSosEsp = true;
	data.winterSnowAvailable = hasSosSnowMato || hasSosEsp;

	for (SeasonId s : kAllSeasons) {
		auto& sc = data.seasons[static_cast<size_t>(s)];
		const auto& ps = parsedIni.seasons[static_cast<size_t>(s)];
		sc.id = s;
		sc.activeByCalendar = seasonActiveByCalendar(parsedIni, s);
		sc.swapActivators = ps.activators;
		sc.swapFurniture = ps.furniture;
		sc.swapMovableStatics = ps.movableStatics;
		sc.swapStatics = ps.statics;
		sc.swapTrees = ps.trees;
		sc.swapFlora = ps.flora;
		sc.swapTerrainLod = ps.terrainLod;
		sc.swapObjectLod = ps.objectLod;
		sc.swapTreeLod = ps.treeLod;
		sc.validWorldspaces.insert(ps.worldspaces.begin(), ps.worldspaces.end());
	}

	FormLookup lookup(model, lo);
	const auto files = listSeasonInis(assets);

	// 1. Load MainFormSwap_WIN.ini (or synthesize if absent and not skipped).
	bool loadedMainWin = false;
	if (!parsedIni.skipWinSwap) {
		for (const auto& f : files) {
			if (classifySeasonIni(f) == SeasonIniKind::MainWin) {
				if (const auto bytes = assets.read(f)) {
					parseSwapIniInto(*bytes, data.seasons[static_cast<size_t>(SeasonId::Winter)], lookup, &parsedIni);
					++data.swapFilesRead;
					loadedMainWin = true;
				}
				break;
			}
		}
		if (!loadedMainWin) {
			synthesizeWinterAutoSwaps(model, lo, parsedIni, data);
			data.synthesizedWinterAuto = true;
		}
	}

	// 2. Load secondary *_WIN/*_SPR/*_SUM/*_AUT and *_SNOW/*_NOSNOW INIs in alphabetical order.
	for (const auto& f : files) {
		const SeasonIniKind kind = classifySeasonIni(f);
		if (kind == SeasonIniKind::Ignore || kind == SeasonIniKind::MainWin)
			continue;
		const auto bytes = assets.read(f);
		if (!bytes)
			continue;
		if (kind == SeasonIniKind::Snow) {
			parseSnowIniInto(*bytes, data.snowBlacklist, lookup);
			++data.snowFilesRead;
			continue;
		}
		SeasonId sid = SeasonId::Default;
		switch (kind) {
		case SeasonIniKind::Win: sid = SeasonId::Winter; break;
		case SeasonIniKind::Spr: sid = SeasonId::Spring; break;
		case SeasonIniKind::Sum: sid = SeasonId::Summer; break;
		case SeasonIniKind::Aut: sid = SeasonId::Autumn; break;
		default: break;
		}
		if (sid != SeasonId::Default) {
			parseSwapIniInto(*bytes, data.seasons[static_cast<size_t>(sid)], lookup, nullptr);
			++data.swapFilesRead;
		}
	}

	// Export sorted extra keys/EDIDs for PluginKey.
	auto exportSorted = [](const std::unordered_set<uint64_t>& src, std::vector<uint64_t>& dst) {
		dst.assign(src.begin(), src.end());
		std::ranges::sort(dst);
	};
	exportSorted(lookup.extraBaseKeys, data.extraBaseKeys);
	exportSorted(lookup.extraBaseEdids, data.extraBaseEdids);
	exportSorted(lookup.extraLtexKeys, data.extraLtexKeys);
	exportSorted(lookup.extraLtexEdids, data.extraLtexEdids);
	return data;
}

uint64_t seasonsOutcome(const SeasonsData& seasons, const world::WorldModel& model, uint32_t worldId, const world::TerrainLayers* layers)
{
	const auto wit = model.worlds.find(worldId);
	if (wit == model.worlds.end())
		return 0;
	const auto active = seasons.activeSeasonsForWorld(wit->second.editorId);
	if (active.empty())
		return 0;

	std::unordered_set<uint32_t> bases;
	for (const auto& [id, ws] : model.worlds)
		if (id == worldId || (ws.parent == worldId && (ws.parentFlags & world::kParentUseLod)))
			for (const auto& [_, p] : ws.refs)
				bases.insert(p.base);
	std::unordered_set<uint32_t> landTextures;
	if (layers)
		for (const auto& [_, cell] : layers->cells())
			for (const auto& q : cell.quadrants) {
				landTextures.insert(q.base);
				for (const auto& l : q.alpha)
					landTextures.insert(l.texture);
			}

	// By FormKey: runtime IDs move with the load order.
	using Swap = std::pair<uint64_t, uint64_t>;
	Fnv h;
	auto addSorted = [&](std::vector<Swap>& swaps) {
		std::ranges::sort(swaps);
		h.add(swaps.size());
		for (const auto& [from, to] : swaps)
			h.add(from).add(to);
	};
	for (SeasonId s : active) {
		const auto& sc = seasons.get(s);
		h.add(s).add(sc.swapTerrainLod).add(sc.swapObjectLod).add(sc.swapTreeLod);
		std::vector<Swap> swaps;
		for (uint32_t id : bases)
			if (const auto b = model.bases.find(id); b != model.bases.end())
				if (const uint32_t to = sc.swapBase(id, b->second.kind); to != id)
					swaps.emplace_back(model.formKeys.of(id), model.formKeys.of(to));
		addSorted(swaps);
		swaps.clear();
		for (const auto& [from, to] : sc.ltexSwaps)
			if (landTextures.contains(from))
				swaps.emplace_back(model.formKeys.of(from), model.formKeys.of(to));
		addSorted(swaps);
		if (s == SeasonId::Winter) {
			h.add(seasons.winterSnowAvailable);
			swaps.clear();
			for (uint32_t id : seasons.snowBlacklist)
				swaps.emplace_back(model.formKeys.of(id), 0);
			addSorted(swaps);
		}
	}
	return h.h;
}

ScopedSeasonRefs::ScopedSeasonRefs(world::WorldModel& model, uint32_t worldId, const SeasonConfig& season)
{
	auto applyWorld = [&](world::Worldspace& ws) {
		for (auto& [id, p] : ws.refs) {
			const auto bit = model.bases.find(p.base);
			if (bit == model.bases.end())
				continue;
			const uint32_t swapped = season.swapBase(p.base, bit->second.kind);
			if (swapped != p.base) {
				saved_.push_back({&p, p.base});
				p.base = swapped;
				swappedRefs_.insert(id);
			}
		}
	};
	if (const auto wit = model.worlds.find(worldId); wit != model.worlds.end())
		applyWorld(wit->second);
	for (auto& [cid, cw] : model.worlds)
		if (cw.parent == worldId && (cw.parentFlags & world::kParentUseLod))
			applyWorld(cw);
}

ScopedSeasonRefs::~ScopedSeasonRefs()
{
	for (const auto& s : saved_)
		s.placement->base = s.origBase;
}

}
