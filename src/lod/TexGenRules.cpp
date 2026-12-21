#include "TexGenRules.h"
#include "vfs/Mo2Instance.h"
#include "util/Files.h"
#include "util/Text.h"

#include "util/Hash.h"

#include <cmath>
#include <algorithm>
#include <charconv>
#include <format>
#include <sstream>

namespace lodlite::lod {

uint8_t texGenTint(double v, float gamma, int brightness)
{
	if (gamma > 0 && gamma != 1)
		v = 255.0 * std::pow(v / 255.0, 1.0 / gamma);
	return static_cast<uint8_t>(std::clamp(std::lround(v + brightness), 0l, 255l));
}

namespace fs = std::filesystem;

namespace {
	constexpr std::string_view kPrefix = "dyndolod_sse_texgen_";

	template <class T>
	bool num(const std::string& s, T& v)
	{
		const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
		return r.ec == std::errc() && r.ptr == s.data() + s.size();
	}

	struct RuleFile {
		std::string name;  // lower-case file name
		std::string text;
		std::string kind;  // noalpha, alpha, copy
		std::string plugin;  // plugin key
		std::string origin;  // the Configs folder, or the mod / archive shipping it
	};

	// "dyndolod_sse_texgen_noalpha_skyrimesm.txt" -> kind, plugin key; false for other files
	// (billboard rules: lodlite bakes its own tree impostors).
	bool parseName(RuleFile& f)
	{
		if (!f.name.starts_with(kPrefix) || !f.name.ends_with(".txt"))
			return false;
		const std::string rest = f.name.substr(kPrefix.size(), f.name.size() - kPrefix.size() - 4);
		const size_t us = rest.find('_');
		if (us == std::string::npos)
			return false;
		f.kind = rest.substr(0, us);
		f.plugin = rest.substr(us + 1);
		return f.kind == "noalpha" || f.kind == "alpha" || f.kind == "copy";
	}
}

bool parseTexGenRuleLine(std::string_view line, TexGenTile& tile, TexGenRule& shape)
{
	const auto c = splitTrimmed(line, '\t');
	if (c.size() < 12 || !num(c[0], tile.brightness) || !num(c[1], tile.gamma[0]) || !num(c[2], tile.gamma[1]) || !num(c[3], tile.gamma[2]))
		return false;
	tile.source = vfs::normalizePath(c[4]);
	shape.dest = vfs::normalizePath(c[9]);
	if (iequals(c[5], "x") && iequals(c[11], "x")) {
		// Whole-texture copy/strip-alpha rule (e.g. fxwhitewater01.dds -> fxwhitewater01noalpha.dds).
		// Skip in-place rules (source == dest, glow maps) that only retint existing textures.
		if (tile.source == shape.dest)
			return false;
		tile.w = tile.h = 1.0f;
		tile.x = tile.y = 0.0f;
		shape.width = shape.height = 1.0f;
		return true;
	}
	if (!num(c[5], tile.w) || !num(c[6], tile.h) || !num(c[7], tile.x) || !num(c[8], tile.y) || !num(c[10], shape.width) || !num(c[11], shape.height) ||
		tile.w <= 0 || tile.h <= 0 || shape.width <= 0 || shape.height <= 0)
		return false;
	return true;
}

std::string formatTexGenRuleLine(const TexGenTile& t, const TexGenRule& rule)
{
	return std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}", t.brightness, t.gamma[0], t.gamma[1], t.gamma[2], t.source, t.w, t.h, t.x, t.y, rule.dest,
		rule.width, rule.height);
}

std::string texGenPluginKey(std::string_view pluginFile)
{
	std::string k;
	for (char c : pluginFile)
		if (isalnum(static_cast<unsigned char>(c)) || c == '_')
			k += lowerChar(c);
	return k;
}

TexGenRules TexGenRules::load(const std::vector<fs::path>& configDirs, const vfs::AssetSource& assets, const std::vector<std::string>& activePlugins,
	std::vector<std::string>* notes)
{
	std::map<std::string, RuleFile> byName;  // the mod's copy replaces DynDOLOD's
	for (const auto& dir : configDirs) {
		std::error_code ec;
		for (const auto& e : fs::directory_iterator(dir, ec)) {
			RuleFile f;
			f.name = lower(pathU8(e.path().filename()));
			if (!e.is_regular_file() || !parseName(f))
				continue;
			f.text = readText(e.path());
			f.origin = pathU8(dir);
			byName[f.name] = std::move(f);
		}
	}
	assets.listFiles("dyndolod", [&](const std::string& path) {
		RuleFile f;
		f.name = path.substr(path.find_last_of('\\') + 1);
		if (path.find('\\') != std::string("dyndolod").size() || !parseName(f))
			return;
		if (auto b = assets.read(path)) {
			f.text.assign(b->begin(), b->end());
			f.origin = assets.origin(path);
			byName[f.name] = std::move(f);
		}
	});

	std::map<std::string, size_t> order;  // plugin key -> load order position
	for (size_t i = 0; i < activePlugins.size(); ++i)
		order.try_emplace(texGenPluginKey(activePlugins[i]), i);
	std::vector<const RuleFile*> files;
	for (auto& [n, f] : byName)
		if (order.contains(f.plugin))
			files.push_back(&f);
	// Load order; one plugin's files by name.
	std::ranges::stable_sort(files, [&](const RuleFile* a, const RuleFile* b) { return order[a->plugin] < order[b->plugin]; });

	TexGenRules r;
	Fnv h;
	std::map<std::string, const RuleFile*> owner;  // dest -> file whose lines define it
	size_t bad = 0;
	for (const RuleFile* f : files) {
		r.sources_.push_back({f->name, f->origin});
		h.str(f->name).str(f->text);
		std::istringstream in(f->text);
		for (std::string line; std::getline(in, line);) {
			if (line.empty() || line.starts_with("//") || line.starts_with(";") || line.find_first_not_of(" \t\r") == std::string::npos)
				continue;
			if (f->kind == "copy") {
				auto c = splitTrimmed(line, ',');
				if (c.size() == 2)
					r.copies_[vfs::normalizePath(c[1])] = vfs::normalizePath(c[0]);
				continue;
			}
			TexGenTile t;
			TexGenRule shape;
			if (!parseTexGenRuleLine(line, t, shape)) {
				++bad;
				continue;
			}
			const std::string& dest = shape.dest;
			auto& rule = r.rules_[dest];
			if (owner[dest] != f) {  // first line of this file for it: a later file redefines it
				owner[dest] = f;
				rule = TexGenRule{};
				rule.dest = dest;
			}
			rule.width = shape.width;
			rule.height = shape.height;
			rule.alpha = f->kind == "alpha";
			rule.tiles.push_back(std::move(t));
		}
	}
	r.fingerprint_ = h.h;
	if (notes) {
		notes->push_back(std::format("TexGen rules: {} LOD textures from {} rule files ({} files found)", r.rules_.size(), r.sources_.size(), byName.size()));
		if (bad)
			notes->push_back(std::format("TexGen rules: {} lines not understood, skipped", bad));
	}
	return r;
}

const TexGenRule* TexGenRules::find(std::string_view dest) const
{
	auto it = rules_.find(dest);
	return it == rules_.end() ? nullptr : &it->second;
}

std::string TexGenRules::normalAlias(std::string_view path) const
{
	auto it = copies_.find(path);
	return it == copies_.end() ? std::string() : it->second;
}

void TexGenRules::addMissing(std::vector<TexGenRule> rules)
{
	// The fingerprint goes into every chunk's hash; a chunk depends only on which LOD textures have a
	// rule, so only the names go in. Tiles and tint are refitted when a source texture changes; the
	// stitched texture's own key (TexGenTextures) and the atlas slot's stamp follow that, no chunk does.
	// In LOD texture order: the same rules give the same fingerprint whatever order the files list in.
	std::ranges::sort(rules, {}, &TexGenRule::dest);
	Fnv h;
	h.add(fingerprint_);
	size_t added = 0;
	for (auto& r : rules) {
		if (rules_.contains(r.dest))
			continue;
		h.str(r.dest);
		rules_.emplace(r.dest, std::move(r));
		++added;
	}
	if (added)
		fingerprint_ = h.h;
}


std::vector<fs::path> texGenRuleFolders(const vfs::Mo2Instance& mo2)
{
	std::vector<fs::path> dirs;
	for (const auto& exe : mo2.executables()) {
		const std::string n = lower(pathU8(exe.filename()));
		std::error_code ec;
		const fs::path d = exe.parent_path() / "Edit Scripts" / "DynDOLOD" / "Configs";
		if ((n.starts_with("texgen") || n.starts_with("dyndolod")) && fs::is_directory(d, ec) && std::ranges::find(dirs, d) == dirs.end())
			dirs.push_back(d);
	}
	return dirs;
}

}
