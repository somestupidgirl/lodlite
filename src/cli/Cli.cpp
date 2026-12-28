#include "Cli.h"

#include "LodOutput.h"
#include "LodModels.h"
#include "TexGenDerivedRules.h"
#include "TexGenRules.h"
#include "TreeImpostors.h"
#include "TreeLight.h"
#include "util/Text.h"
#include "vfs/Mo2Assets.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <climits>
#include <print>
#include <ranges>
#include <stdexcept>

namespace lodlite::cli {

namespace {

	// A whole number for option k, at least min.
	int toInt(const std::string& k, std::string_view v, int min = INT_MIN)
	{
		int r = 0;
		const auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), r);
		if (ec != std::errc{} || end != v.data() + v.size())
			throw std::runtime_error(std::format("{}: not a whole number: {}", k, v));
		if (r < min)
			throw std::runtime_error(std::format("{}: at least {}", k, min));
		return r;
	}

	// A factor from 0 to 4 (TreeBrightness).
	float toFactor(const std::string& k, std::string_view v)
	{
		float r = 0;
		const auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), r);
		if (ec != std::errc{} || end != v.data() + v.size() || !(r >= 0.0f && r <= 4.0f))
			throw std::runtime_error(std::format("{}: a number from 0 to 4: {}", k, v));
		return r;
	}

	std::vector<std::string> parseExcludeWorlds(std::string_view v)
	{
		std::vector<std::string> out;
		size_t p = 0;
		while (p < v.size()) {
			size_t q = v.find_first_of(",;", p);
			if (q == std::string_view::npos)
				q = v.size();
			std::string_view tok = v.substr(p, q - p);
			while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.front())))
				tok.remove_prefix(1);
			while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.back())))
				tok.remove_suffix(1);
			if (!tok.empty())
				out.push_back(lower(tok));
			p = q < v.size() ? q + 1 : v.size();
		}
		std::ranges::sort(out);
		out.erase(std::ranges::unique(out).begin(), out.end());
		return out;
	}

}

Args parse(int argc, char** argv)
{
	Args a;
	if (argc > 1)
		a.command = argv[1];
	a.cache = u8path(argv[0]).parent_path() / "cache" / "trees";
	for (int i = 2; i < argc; i += 2) {
		const std::string k = argv[i];
		if (i + 1 >= argc)
			throw std::runtime_error(k + ": no value");
		const std::string v = argv[i + 1];
		if (k == "--instance") a.instance = u8path(v);
		else if (k == "--game") a.mo2.gameDir = u8path(v);
		else if (k == "--data") a.mo2.dataDir = u8path(v);
		else if (k == "--mods") a.mo2.modsDir = u8path(v);
		else if (k == "--overwrite") a.mo2.overwriteDir = u8path(v);
		else if (k == "--profile-dir") a.mo2.profileDir = u8path(v);
		else if (k == "--skyrim-ini") a.mo2.skyrimIni = u8path(v);
		else if (k == "--profile") a.profile = v;
		else if (k == "--world") a.world = v;
		else if (k == "--compare") a.compare = u8path(v);
		else if (k == "--file") a.target = v;
		else if (k == "--lod") a.lod = v;
		else if (k == "--level") a.level = toInt(k, v, 1);
		else if (k == "--x") a.x = toInt(k, v), a.hasXY = true;
		else if (k == "--y") a.y = toInt(k, v), a.hasXY = true;
		else if (k == "--ours") a.ours = u8path(v);
		else if (k == "--top") a.top = toInt(k, v, 0);
		else if (k == "--withtrees") a.withTrees = v != "0";
		else if (k == "--sample") a.sample = toInt(k, v, 0);
		else if (k == "--occ") a.occlusion = v;
		else if (k == "--objects") a.objects = u8path(v);
		else if (k == "--terrainlod") a.terrainLod = v != "0";
		else if (k == "--layers") a.layers = v != "0";
		else if (k == "--textures") a.textures = v != "0";
		else if (k == "--normal-detail") a.normalDetail = v != "0";
		else if (k == "--terrainlod-skip") a.terrainLodSkip = u8path(v);
		else if (k == "--clearances") a.clearances = u8path(v);
		else if (k == "--views") a.views = toInt(k, v, 0);
		else if (k == "--error") a.error = toInt(k, v, 0);
		else if (k == "--size") a.size = toInt(k, v, 0);
		else if (k == "--trees") a.trees = v != "0";
		else if (k == "--impostors") a.impostors = v != "0";
		else if (k == "--crown-brightness") a.crownBrightness = toFactor(k, v);
		else if (k == "--trunk-brightness") a.trunkBrightness = toFactor(k, v);
		else if (k == "--flat-trunk-brightness") a.flatTrunkBrightness = toFactor(k, v);
		else if (k == "--ultra-trees") {  // levels, comma-separated; 0: none
			a.ultraTrees.clear();
			for (size_t p = 0; p < v.size();) {
				const size_t q = v.find(',', p);
				if (const int l = toInt(k, std::string_view(v).substr(p, q - p), 0); l != 0) {
					if (l != 4 && l != 8 && l != 16 && l != 32)
						throw std::runtime_error("--ultra-trees: levels 4, 8, 16, 32 or 0");
					a.ultraTrees.push_back(l);
				}
				p = q == std::string::npos ? v.size() : q + 1;
			}
		}
		else if (k == "--clip") a.clip = v != "0";
		else if (k == "--texgen") a.texGen = v != "0";
		else if (k == "--atlas") a.atlas = v != "0";
		else if (k == "--force") a.force = v != "0";
		else if (k == "--auto-lod") a.autoLod = v != "0";
		else if (k == "--lod-pick-fit") a.lodPickFit = v != "0";
		else if (k == "--terrain") a.terrain = v != "0";
		else if (k == "--derive") a.derive = v != "0";
		else if (k == "--large-refs") {
			if (v != "ring" && v != "engine")
				throw std::runtime_error("--large-refs: ring or engine");
			a.largeRefs = v == "engine" ? lod::LargeRefMode::Engine : lod::LargeRefMode::Ring;
		}
		else if (k == "--texgen-rules") a.texGenRules = u8path(v);
		else if (k == "--texgen-program") a.texGenProgram = v != "0";
		else if (k == "--texgen-derive") a.texGenDerive = v != "0";
		else if (k == "--terrain-tiles") a.terrainTiles = v != "0";
		else if (k == "--terrain-vertex-colors") a.terrainVertexColors = v != "0";
		else if (k == "--seasons") a.seasons = v != "0";
		else if (k == "--cache") a.cache = u8path(v);
		else if (k == "--report") a.report = u8path(v);
		else if (k == "--out") a.out = u8path(v);
		else if (k == "--png") a.png = u8path(v);
		else if (k == "--threads") a.threads = static_cast<unsigned>(toInt(k, v, 0));
		else if (k == "--map-lod32") a.mapLod32 = v != "0";
		else if (k == "--exclude-worlds") a.excludeWorlds = parseExcludeWorlds(v);
		else if (k == "--levels") {
			a.hasLevels = true;
			a.levels.clear();
			for (size_t p = 0; p < v.size();) {
				const size_t q = v.find(',', p);
				a.levels.push_back(toInt(k, std::string_view(v).substr(p, q - p), 1));
				p = q == std::string::npos ? v.size() : q + 1;
			}
		}
		else
			throw std::runtime_error("unknown option " + k);
	}
	return a;
}

vfs::Mo2Instance openInputs(const Args& a, const fs::path& alsoSkip)
{
	std::vector<fs::path> leftOut;
	auto mo2 = lod::openInputs(a.instance, a.profile, alsoSkip, &leftOut, a.mo2);
	for (auto& dir : leftOut)
		std::println("inputs: left out {}", pathU8(dir));
	return mo2;
}

vfs::Mo2Instance openToWrite(const Args& a)
{
	if (!a.out.empty())
		lod::markLodOutput(a.out);
	return openInputs(a);
}

lod::TreeBakeConfig treeBakeConfig(const Args& a, const vfs::AssetSource& assets)
{
	lod::TreeBakeConfig cfg;
	cfg.pbrVertexOcclusion = lod::pbrVertexOcclusion(assets);
	cfg.image.maxSize = a.size ? static_cast<uint32_t>(a.size) : 384;
	return cfg;
}

std::vector<fs::path> texGenRuleDirs(const Args& a, const vfs::Mo2Instance& mo2)
{
	if (!a.texGenRules.empty())
		return {a.texGenRules};
	return lod::texGenRuleFolders(mo2);
}

std::optional<lod::TexGenRules> loadTexGen(const Args& a, const vfs::Mo2Instance& mo2, const vfs::AssetSource& assets, const std::vector<std::string>& plugins)
{
	if (!a.texGen)
		return std::nullopt;
	// --texgen-rules names the folder outright, so --texgen-program 0 only drops the found ones.
	const auto dirs = a.texGenProgram || !a.texGenRules.empty() ? texGenRuleDirs(a, mo2) : std::vector<fs::path>{};
	std::vector<std::string> notes;
	auto rules = lod::TexGenRules::load(dirs, assets, plugins, &notes);
	for (auto& d : dirs)
		std::println("TexGen rule folder: {}", pathU8(d));
	for (auto& n : notes)
		std::println("{}", n);
	if (a.texGenDerive) {
		const auto s = lod::deriveMissingTexGenRules(rules, assets, a.out);
		std::println("TexGen rules derived from shipped LOD textures with none: {} of {} with name candidates ({} fitted, {} cached, {:.1f} s)", s.accepted,
			s.withCandidates, s.fitted, s.cached, s.seconds);
	}
	return rules;
}

std::vector<std::string> worldList(const Args& a)
{
	std::vector<std::string> out;
	if (a.world == "all")
		return out;
	for (auto part : std::views::split(a.world, ','))
		if (std::string w(part.begin(), part.end()); !w.empty())
			out.push_back(w);
	return out;
}

std::vector<std::string> pluginNames(const std::vector<std::pair<std::string, fs::path>>& files)
{
	std::vector<std::string> n;
	for (auto& [name, path] : files)
		n.push_back(name);
	return n;
}

void printLodFitPicks(const lod::LodModelIndex& idx)
{
	const auto s = idx.fitStats();
	if (!s.several)
		return;
	std::println("LOD model files picked by fit to the full model: {} of {} (full model, slot) pairs with several files (--lod-pick-fit 0: last in path order)", s.changed.size(), s.several);
	for (const auto& c : s.changed)
		std::println("  {}: {} (box {:.0f}%) over {} ({:.0f}%)", c.fullModel, c.picked, c.pickedFit * 100, c.pathOrder, c.pathOrderFit * 100);
}

std::optional<std::vector<uint8_t>> readAny(const Args& a)
{
	const fs::path direct = u8path(a.target);
	std::error_code ec;
	if (fs::is_regular_file(direct, ec))
		return readFile(direct);
	if (a.instance.empty())
		return std::nullopt;
	auto mo2 = vfs::Mo2Instance::open(a.instance, a.profile, {}, a.mo2);
	return vfs::Mo2Assets(mo2, pluginNames(mo2.plugins())).read(a.target);
}

}
