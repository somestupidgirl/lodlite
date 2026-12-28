#include "Seasons.h"

#include "FormSpecs.h"
#include "util/Hash.h"
#include "util/Text.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <map>
#include <sstream>

namespace lodlite::lod {

namespace {
	constexpr std::string_view kDll = "skse\\plugins\\po3_seasonsofskyrim.dll";
	constexpr std::string_view kIni = "skse\\plugins\\po3_seasonsofskyrim.ini";
	constexpr std::string_view kGenerated = "mainformswap_win";  // stem of the file the plugin generates
	// The plugin's default for every season's Worldspaces.
	constexpr std::string_view kDefaultWorlds = "Tamriel|MarkarthWorld|RiftenWorld|SolitudeWorld|WhiterunWorld|DLC1HunterHQWorld|DLC2SolstheimWorld";
	constexpr std::array<std::string_view, 4> kSeasonNames{"Winter", "Spring", "Summer", "Autumn"};
	// Month keys of [Settings] and the plugin's defaults (1 winter, 2 spring, 3 summer, 4 autumn).
	constexpr std::array<std::pair<std::string_view, int>, 12> kMonths{{{"Morning Star", 1}, {"Sun's Dawn", 1}, {"First Seed", 2}, {"Rain's Hand", 2},
		{"Second Seed", 2}, {"Mid Year", 3}, {"Sun's Height", 3}, {"Last Seed", 3}, {"Hearthfire", 4}, {"Frost Fall", 4}, {"Sun's Dusk", 4}, {"Evening Star", 1}}};

	std::string trim(std::string_view s)
	{
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
			s.remove_prefix(1);
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
			s.remove_suffix(1);
		return std::string(s);
	}

	std::string text(const vfs::AssetSource& assets, std::string_view path)
	{
		const auto bytes = assets.read(path);
		if (!bytes)
			return {};
		std::string t(reinterpret_cast<const char*>(bytes->data()), bytes->size());
		if (t.starts_with("\xEF\xBB\xBF"))
			t.erase(0, 3);
		return t;
	}

	// Calls fn(section, line) for each line that is not blank, a comment or a section header;
	// sections lower-case. Comments: ';' or '#' first, and anything after ';'.
	template <class Fn>
	void forEachLine(const std::string& t, Fn&& fn)
	{
		std::istringstream in(t);
		std::string section;
		for (std::string line; std::getline(in, line);) {
			if (const size_t semi = line.find(';'); semi != std::string::npos)
				line.resize(semi);
			const std::string l = trim(line);
			if (l.empty() || l.front() == '#')
				continue;
			if (l.front() == '[' && l.back() == ']') {
				section = lower(trim(std::string_view(l).substr(1, l.size() - 2)));
				continue;
			}
			fn(section, l);
		}
	}

	// "section" -> "key" (lower-case) -> value, the last one of a key.
	using Ini = std::map<std::string, std::map<std::string, std::string>>;
	Ini readIni(const std::string& t)
	{
		Ini ini;
		forEachLine(t, [&](const std::string& section, const std::string& line) {
			const size_t eq = line.find('=');
			if (eq != std::string::npos)
				ini[section][lower(trim(std::string_view(line).substr(0, eq)))] = trim(std::string_view(line).substr(eq + 1));
		});
		return ini;
	}

	const std::string* value(const Ini& ini, std::string_view section, std::string_view key)
	{
		const auto s = ini.find(lower(section));
		if (s == ini.end())
			return nullptr;
		const auto k = s->second.find(lower(key));
		return k == s->second.end() ? nullptr : &k->second;
	}

	bool flag(const Ini& ini, std::string_view section, std::string_view key, bool fallback)
	{
		const std::string* v = value(ini, section, key);
		if (!v)
			return fallback;
		const std::string l = lower(*v);
		if (l == "true" || l == "1")
			return true;
		if (l == "false" || l == "0")
			return false;
		return fallback;
	}

	int number(const Ini& ini, std::string_view section, std::string_view key, int fallback)
	{
		const std::string* v = value(ini, section, key);
		int n = fallback;
		if (v)
			std::from_chars(v->data(), v->data() + v->size(), n);
		return n;
	}

	std::string stemOf(std::string_view path) { return lower(fileStem(path)); }

	enum class Section { None, LandTextures, Bases };
	struct SectionKind {
		Section section = Section::None;
		world::BaseKind kind{};
	};
	SectionKind sectionKind(std::string_view s)
	{
		using K = world::BaseKind;
		if (s == "landtextures") return {Section::LandTextures};
		if (s == "activators") return {Section::Bases, K::Activator};
		if (s == "furniture") return {Section::Bases, K::Furniture};
		if (s == "movablestatics") return {Section::Bases, K::MovableStatic};
		if (s == "statics") return {Section::Bases, K::Static};
		if (s == "trees") return {Section::Bases, K::Tree};
		if (s == "flora") return {Section::Bases, K::Flora};
		return {};  // [Worldspaces], [VisualEffects] (not LOD), anything else
	}

	// The season's switches for a section; generated: the file the plugin wrote ([Winter] Skip ...).
	bool sectionOn(const SeasonConfig& s, const SectionKind& k, bool generated)
	{
		using K = world::BaseKind;
		if (k.section == Section::LandTextures)
			return !(generated && s.skipLandTextures);
		switch (k.kind) {
		case K::Activator: return s.activators && !(generated && s.skipActivators);
		case K::Furniture: return s.furniture && !(generated && s.skipFurniture);
		case K::MovableStatic: return s.movableStatics && !(generated && s.skipMovableStatics);
		case K::Static: return s.statics && !(generated && s.skipStatics);
		case K::Tree: return s.trees && s.treeLod && !(generated && s.skipTrees);  // Tree LOD off: the season keeps the default trees
		case K::Flora: return s.flora;
		default: return false;
		}
	}
}

std::string seasonalName(std::string_view world, std::string_view season)
{
	return season.empty() ? std::string(world) : std::format("{}.{}", world, season);
}

bool SeasonConfig::appliesTo(std::string_view world) const { return worlds.contains(lower(world)); }

std::vector<const SeasonConfig*> SeasonsConfig::forWorld(std::string_view world) const
{
	std::vector<const SeasonConfig*> r;
	for (const auto& s : seasons)
		if (s.appliesTo(world))
			r.push_back(&s);
	return r;
}

SeasonsConfig readSeasonsConfig(const vfs::AssetSource& assets, bool enabled)
{
	SeasonsConfig cfg;
	if (!enabled || !assets.stamp(kDll))
		return cfg;
	cfg.installed = true;
	const Ini ini = readIni(text(assets, kIni));
	cfg.seasonType = number(ini, "Settings", "Season Type", 5);

	// The seasons the calendar (or a permanent season) can show.
	std::set<int> shown;
	if (cfg.seasonType >= 1 && cfg.seasonType <= 4)
		shown.insert(cfg.seasonType);
	else if (cfg.seasonType == 5)
		for (const auto& [month, fallback] : kMonths)
			if (const int s = number(ini, "Settings", month, fallback); s >= 1 && s <= 4)
				shown.insert(s);
	if (cfg.seasonType == 0)
		cfg.notes.push_back("Season Type = 0 (seasons disabled): no seasonal LOD");

	// Swap files directly in Seasons\, in the plugin's order (later files win): the winter file it
	// generates, then the others by name as std::string sorts them, upper case before '_' before
	// lower case. It leaves out any other file named *MainFormSwap*.
	struct SwapFile {
		std::string path, name;
		bool generated;
	};
	std::vector<SwapFile> files;
	assets.listFiles("seasons", [&](const std::string& p) {
		if (!p.ends_with(".ini") || std::ranges::count(p, '\\') != 1)
			return;
		SwapFile f{p, assets.fileName(p), stemOf(p) == kGenerated};
		if (f.generated || !f.name.contains("MainFormSwap"))
			files.push_back(std::move(f));
	});
	std::ranges::sort(files, [](const SwapFile& a, const SwapFile& b) { return a.generated != b.generated ? a.generated : a.name < b.name; });

	for (size_t i = 0; i < kSeasonSuffixes.size(); ++i) {
		SeasonConfig s;
		s.suffix = kSeasonSuffixes[i];
		s.name = kSeasonNames[i];
		const std::string_view sec = s.name;
		s.objectLod = flag(ini, sec, "Object LOD", true);
		s.terrainLod = flag(ini, sec, "Terrain LOD", true);
		s.treeLod = flag(ini, sec, "Tree LOD", true);
		s.activators = flag(ini, sec, "Activators", true);
		s.furniture = flag(ini, sec, "Furniture", true);
		s.movableStatics = flag(ini, sec, "Movable Statics", true);
		s.statics = flag(ini, sec, "Statics", true);
		s.trees = flag(ini, sec, "Trees", true);
		s.flora = flag(ini, sec, "Flora", true);
		if (s.suffix == "WIN") {
			s.ignoreGenerated = flag(ini, sec, "Ignore auto generated WIN formswap", false);
			s.skipLandTextures = flag(ini, sec, "Skip Land Textures", false);
			s.skipActivators = flag(ini, sec, "Skip Activator", false);
			s.skipFurniture = flag(ini, sec, "Skip Furniture", false);
			s.skipMovableStatics = flag(ini, sec, "Skip Movable Statics", false);
			s.skipStatics = flag(ini, sec, "Skip Statics", false);
			s.skipTrees = flag(ini, sec, "Skip Tree", false);
		}
		const std::string* worlds = value(ini, sec, "Worldspaces");
		for (const auto& w : splitTrimmed(worlds ? std::string_view(*worlds) : kDefaultWorlds, '|'))
			if (!w.empty())
				s.worlds.insert(lower(w));

		const std::string tail = "_" + lower(s.suffix);
		for (const auto& f : files) {
			if (!stemOf(f.path).ends_with(tail) || (f.generated && s.ignoreGenerated))
				continue;
			s.swapFiles.push_back(f.path);
			forEachLine(text(assets, f.path), [&](const std::string& section, const std::string& line) {
				if (section == "worldspaces") {
					const std::string w = trim(std::string_view(line).substr(0, line.find('=')));
					if (!w.empty())
						s.worlds.insert(lower(w));
				}
			});
		}

		if (!shown.contains(int(i) + 1)) {
			if (cfg.seasonType != 0)
				cfg.notes.push_back(std::format("{} ({}): not shown by the calendar or Season Type", s.name, s.suffix));
		} else if (s.swapFiles.empty())
			cfg.notes.push_back(std::format("{} ({}): no Seasons\\*_{}.ini swap files: the default LOD shows", s.name, s.suffix, s.suffix));
		else if (!s.objectLod && !s.terrainLod)
			cfg.notes.push_back(std::format("{} ({}): Object LOD and Terrain LOD are off in po3_SeasonsOfSkyrim.ini", s.name, s.suffix));
		else
			cfg.seasons.push_back(std::move(s));
	}
	return cfg;
}

uint64_t seasonsKey(const SeasonsConfig& cfg, const vfs::AssetSource& assets)
{
	if (cfg.seasons.empty())
		return 0;
	Fnv h;
	h.add(1);  // season reader version
	for (const auto& s : cfg.seasons) {
		h.str(s.suffix).add(s.objectLod).add(s.terrainLod).add(s.treeLod);
		h.add(s.activators).add(s.furniture).add(s.movableStatics).add(s.statics).add(s.trees).add(s.flora);
		h.add(s.ignoreGenerated).add(s.skipLandTextures).add(s.skipActivators).add(s.skipFurniture).add(s.skipMovableStatics).add(s.skipStatics).add(s.skipTrees);
		for (const auto& w : s.worlds)
			h.str(w);
		for (const auto& f : s.swapFiles)
			h.str(f).add(assets.stamp(f));
	}
	return h.h;
}

SeasonSwaps resolveSeasonSwaps(const SeasonConfig& season, const world::WorldModel& model, const esp::LoadOrder& lo, const vfs::AssetSource& assets)
{
	SeasonSwaps sw;
	const FormSpecs specs(model, lo);
	auto noteMissingBase = [&](const std::string& spec, uint32_t id) {
		if (id && model.bases.contains(id))
			return;
		if (!spec.contains('~'))
			sw.missingBaseEdids.push_back(Fnv{}.str(lower(spec)).h);
		else if (const uint64_t k = FormSpecs::parseFormKey(spec))
			sw.missingBases.push_back(k);
	};
	auto noteMissingLand = [&](const std::string& spec, uint32_t id) {
		if (const uint64_t k = id && model.landTextures.contains(id) ? 0 : FormSpecs::parseFormKey(spec))
			sw.missingLand.push_back(k);
	};
	for (const auto& f : season.swapFiles) {
		const bool generated = stemOf(f) == kGenerated;
		forEachLine(text(assets, f), [&](const std::string& section, const std::string& line) {
			const SectionKind k = sectionKind(section);
			if (k.section == Section::None)
				return;
			const auto cols = splitTrimmed(std::string_view(line).substr(0, line.find('=')), '|');
			if (cols.size() != 2)
				return;
			++sw.lines;
			if (!sectionOn(season, k, generated)) {
				++sw.wrongSection;
				return;
			}
			if (k.section == Section::LandTextures) {
				// LTEX keep no editor ID in the model: only "0xID~Plugin" resolves.
				const uint32_t from = specs.resolvePluginForm(cols[0]), to = specs.resolvePluginForm(cols[1]);
				if (!from || !to || !model.landTextures.contains(from) || !model.landTextures.contains(to)) {
					++sw.unresolved;
					noteMissingLand(cols[0], from);
					noteMissingLand(cols[1], to);
					return;
				}
				sw.landTextures[from] = to;
				return;
			}
			const uint32_t from = specs.resolveBase(cols[0]), to = specs.resolveBase(cols[1]);
			const auto b = model.bases.find(from);
			noteMissingBase(cols[1], to);
			if (!from || !to || b == model.bases.end()) {
				++sw.unresolved;
				noteMissingBase(cols[0], from);
				return;
			}
			if (b->second.kind != k.kind) {
				++sw.wrongSection;
				return;
			}
			sw.bases[from] = to;
		});
	}
	return sw;
}

SeasonSwapUndo applySeasonSwaps(world::WorldModel& model, const std::vector<uint32_t>& worldIds, const SeasonConfig& season, const SeasonSwaps& swaps)
{
	SeasonSwapUndo undo;
	if (swaps.bases.empty())
		return undo;
	for (uint32_t id : worldIds) {
		const auto w = model.worlds.find(id);
		if (w == model.worlds.end() || !season.appliesTo(w->second.editorId))
			continue;
		for (auto& [rid, p] : w->second.refs)
			if (const auto it = swaps.bases.find(p.base); it != swaps.bases.end()) {
				undo.emplace_back(&p, p.base);
				p.base = it->second;
			}
	}
	return undo;
}

void undoSeasonSwaps(SeasonSwapUndo& undo)
{
	for (auto& [p, base] : undo)
		p->base = base;
	undo.clear();
}

}
