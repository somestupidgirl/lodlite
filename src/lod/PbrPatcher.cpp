#include "PbrPatcher.h"
#include "util/Text.h"

#include "util/Hash.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <unordered_map>

namespace lodlite::lod {

namespace {
	using json = nlohmann::json;

	bool icontains(std::string_view haystackLower, const std::string& needleLower) { return haystackLower.find(needleLower) != std::string_view::npos; }

	// The path without its extension (PGNIFUtil::texBase without a slot).
	std::string stripExtension(std::string s)
	{
		const size_t slash = s.find_last_of('\\');
		if (const size_t dot = s.rfind('.'); dot != std::string::npos && (slash == std::string::npos || dot > slash))
			s.resize(dot);
		return s;
	}

	// PGNIFUtil::texSuffixMap by slot, in the map's key order (the first suffix that fits is cut).
	const std::array<std::vector<std::string>, 9> kSlotSuffixes = {{
		{"_d", "mask"},                        // diffuse
		{"_msn", "_n"},                        // normal
		{"_g", "_sk"},                         // glow
		{"_p"},                                // parallax
		{"_e"},                                // cubemap
		{"_em", "_envmask", "_m", "_rmaos"},   // env mask
		{"_cnr", "_f", "_i", "_s"},            // multilayer
		{"_b", "_bl", "_flow"},                // backlight
		{},
	}};

	// PGNIFUtil::texBase(path, slot): lower case, no extension, the slot's suffix cut.
	std::string texBase(const std::string& path, size_t slot)
	{
		std::string s = stripExtension(lowerPath(path));
		for (auto& suffix : kSlotSuffixes[slot])
			if (s.ends_with(suffix))
				return s.substr(0, s.size() - suffix.size());
		return s;
	}

	std::string texturesPath(const std::string& p)
	{
		std::string s = vfs::normalizePath(p);
		return s.empty() || s.starts_with("textures\\") ? s : "textures\\" + s;
	}

	bool isTrue(const json& j, const char* key)
	{
		auto it = j.find(key);
		return it != j.end() && it->is_boolean() && it->get<bool>();
	}

	std::optional<bool> boolOf(const json& j, const char* key)
	{
		auto it = j.find(key);
		return it != j.end() && it->is_boolean() ? std::optional(it->get<bool>()) : std::nullopt;
	}

	std::optional<float> numberOf(const json& j, const char* key)
	{
		auto it = j.find(key);
		return it != j.end() && it->is_number() ? std::optional(it->get<float>()) : std::nullopt;
	}

	// '*' any run, '?' one character; both lower case.
	bool wildcard(std::string_view pattern, std::string_view s)
	{
		size_t p = 0, i = 0, star = std::string_view::npos, mark = 0;
		while (i < s.size()) {
			if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == s[i])) {
				++p, ++i;
			} else if (p < pattern.size() && pattern[p] == '*') {
				star = p++, mark = i;
			} else if (star != std::string_view::npos) {
				p = star + 1, i = ++mark;
			} else {
				return false;
			}
		}
		while (p < pattern.size() && pattern[p] == '*')
			++p;
		return p == pattern.size();
	}

	constexpr const char* kSettings = "skse\\plugins\\pglite\\settings.json";
	constexpr const char* kModRules = "skse\\plugins\\pglite\\modrules.json";
	constexpr const char* kDll = "skse\\plugins\\pglite.dll";

	std::optional<json> readJson(const vfs::AssetSource& assets, std::string_view path)
	{
		auto bytes = assets.read(path);
		if (!bytes)
			return std::nullopt;
		auto j = json::parse(bytes->begin(), bytes->end(), nullptr, false);
		return j.is_discarded() ? std::nullopt : std::optional(std::move(j));
	}
}

struct PbrPatcher::Config {
	std::string path;
	std::optional<int64_t> rank;  // rankOf the file; none: its mod is disabled in PGLite
};

struct PbrPatcher::Entry {
	uint32_t config = 0;
	std::string matchField;   // texBase of match_normal, else match_diffuse ("\..."); empty: a matchN entry
	std::string pathContains, nifFilter, rename;
	bool hasPathContains = false, hasNifFilter = false, hasRename = false;
	bool del = false, lockDiffuse = false, lockNormal = false, lockEmissive = false, lockParallax = false, lockCubemap = false;
	bool lockRmaos = false, lockCnr = false, lockSubsurface = false;
	std::optional<bool> emissive, parallax;
	std::optional<std::string> cubemap;
	bool coatNormal = false, fuzzTexture = false, subsurface = false;
	std::optional<float> roughnessScale, specularLevel, subsurfaceOpacity;
	std::optional<std::array<float, 3>> subsurfaceColor;
	std::optional<bool> shinesThrough;  // subsurface light (not a coat's diffuse, which shares slot 8)
	std::array<std::optional<std::string>, 8> slot;  // slot1..slot8
};

struct PbrPatcher::Rules {
	std::vector<Config> configs;
	std::vector<Entry> entries;  // config order: index = sequence
	std::unordered_map<std::string, std::vector<uint32_t>> normalSuffix, diffuseSuffix;  // texBase("\...") -> entries
	std::vector<uint32_t> pathContains;
	std::array<std::unordered_map<std::string, std::vector<uint32_t>>, 8> matchX;  // slot -> full path -> entries
	struct ModRule {
		bool enabled = false;
		int priority = -1;
	};
	std::unordered_map<std::string, ModRule> modRules;  // lower-case mod name -> PGLite's rule
};

PbrPatcher::PbrPatcher(const vfs::AssetSource& assets) : assets_(assets) {}
PbrPatcher::~PbrPatcher() = default;

std::unique_ptr<PbrPatcher> PbrPatcher::forPGLite(const vfs::AssetSource& assets)
{
	if (!assets.stamp(kDll))
		return nullptr;
	// PGLite's defaults when it has written no settings yet.
	bool truePbr = true, looseOrder = true;
	std::vector<std::string> blocklist{"*\\cameras\\*", "*\\dyndolod\\*", "*\\lod\\*", "*_lod_*", "*_lod.*", "*\\markers\\*"}, allowlist;
	if (auto s = readJson(assets, kSettings); s && s->contains("params")) {
		const json& p = (*s)["params"];
		if (auto sp = p.find("shaderpatcher"); sp != p.end() && sp->is_object())
			truePbr = boolOf(*sp, "truepbr").value_or(true);
		if (auto mm = p.find("modmanager"); mm != p.end() && mm->is_object())
			looseOrder = boolOf(*mm, "mo2useloosefileorder").value_or(true);
		if (auto pr = p.find("processing"); pr != p.end() && pr->is_object()) {
			auto list = [&](const char* k, std::vector<std::string>& out) {
				if (auto it = pr->find(k); it != pr->end() && it->is_array()) {
					out.clear();
					for (auto& v : *it)
						if (v.is_string())
							out.push_back(lowerPath(v.get<std::string>()));
				}
			};
			list("blocklist", blocklist);
			list("allowlist", allowlist);
		}
	}
	if (!truePbr)
		return nullptr;
	std::unique_ptr<PbrPatcher> p(new PbrPatcher(assets));
	p->blocklist_ = std::move(blocklist);
	p->allowlist_ = std::move(allowlist);
	p->looseOrder_ = looseOrder;
	assets.listFiles("pbrnifpatcher", [&](const std::string& f) {
		if (f.ends_with(".json"))
			p->configPaths_.push_back(f);
	});
	std::ranges::sort(p->configPaths_);

	// Content-hash settings.json and modrules.json so mtime-only touches do not invalidate LOD.
	auto contentHash = [&](std::string_view path) -> uint64_t {
		if (const auto bytes = assets.read(path))
			return Fnv{}.bytes(bytes->data(), bytes->size()).h;
		return 0;
	};
	// Relative priority rank among PBR config files (invariant to adding/moving unrelated mods).
	std::vector<std::pair<uint32_t, size_t>> ordered;
	ordered.reserve(p->configPaths_.size());
	for (size_t i = 0; i < p->configPaths_.size(); ++i)
		ordered.emplace_back(assets.priority(p->configPaths_[i]), i);
	std::ranges::sort(ordered);

	p->configPriorities_.reserve(ordered.size());
	std::vector<uint32_t> relRank(p->configPaths_.size(), 0);
	uint32_t rank = 0;
	for (size_t k = 0; k < ordered.size(); ++k) {
		if (k > 0 && ordered[k].first != ordered[k - 1].first)
			++rank;
		relRank[ordered[k].second] = rank;
		if (p->configPriorities_.empty() || p->configPriorities_.back() != ordered[k].first)
			p->configPriorities_.push_back(ordered[k].first);
	}

	Fnv h;
	h.add(uint64_t{2}).add(assets.stamp(kDll)).add(contentHash(kSettings)).add(contentHash(kModRules));
	for (size_t i = 0; i < p->configPaths_.size(); ++i) {
		const auto& f = p->configPaths_[i];
		const auto m = assets.mod(f);
		h.str(f).add(assets.stamp(f)).str(m ? lowerPath(m->name) : std::string{}).add(relRank[i]);
	}
	p->key_ = h.h;
	return p;
}

uint32_t PbrPatcher::textureBracket(std::string_view dataPath) const
{
	if (configPriorities_.empty())
		return 0;
	const uint32_t prio = assets_.priority(dataPath);
	return static_cast<uint32_t>(std::ranges::lower_bound(configPriorities_, prio) - configPriorities_.begin());
}

const PbrPatcher::Rules& PbrPatcher::rules() const
{
	std::call_once(loaded_, [this] {
		auto r = std::make_unique<Rules>();
		// Selector fields PGLib reads as strings: an entry with another type is skipped.
		static const std::vector<std::string> selectors = {"texture", "match_normal", "match_diffuse", "path_contains", "nif_filter", "rename", "match1", "match2",
			"match3", "match4", "match5", "match6", "match7", "match8"};
		if (auto m = readJson(assets_, kModRules); m && m->is_object())
			for (auto& [name, v] : m->items())
				if (v.is_object()) {
					const auto p = v.find("priority");
					r->modRules[lowerPath(name)] = {boolOf(v, "enabled").value_or(false), p != v.end() && p->is_number_integer() ? p->get<int>() : -1};
				}
		for (auto& path : configPaths_) {
			auto j = readJson(assets_, path);
			if (!j)
				continue;
			json defaults = json::object(), list;
			if (j->is_object()) {
				if (!j->contains("default") || !j->contains("entries"))
					continue;
				defaults = (*j)["default"];
				list = (*j)["entries"];
			} else {
				list = std::move(*j);
			}
			if (!list.is_array())
				continue;
			const uint32_t config = static_cast<uint32_t>(r->configs.size());
			r->configs.push_back({path, rankOf(*r, path, true)});
			for (auto& e : list) {
				if (!e.is_object())
					continue;
				if (defaults.is_object())
					for (auto& [k, v] : defaults.items())
						if (!e.contains(k))
							e[k] = v;
				if (std::ranges::any_of(selectors, [&](const std::string& k) { return e.contains(k) && !e[k].is_string(); }))
					continue;
				if (e.contains("texture"))
					e["match_diffuse"] = e["texture"];
				auto field = [&](const char* k) {  // filename fields start with a backslash
					std::string s = e[k].get<std::string>();
					return s.starts_with('\\') ? s : "\\" + s;
				};
				Entry x;
				x.config = config;
				const uint32_t id = static_cast<uint32_t>(r->entries.size());
				if (e.contains("match_normal"))
					r->normalSuffix[stripExtension(lowerPath(field("match_normal")))].push_back(id);
				if (e.contains("match_diffuse"))
					r->diffuseSuffix[stripExtension(lowerPath(field("match_diffuse")))].push_back(id);
				if (e.contains("match_normal") || e.contains("match_diffuse"))
					x.matchField = stripExtension(lowerPath(field(e.contains("match_normal") ? "match_normal" : "match_diffuse")));
				if ((x.hasPathContains = e.contains("path_contains"))) {
					x.pathContains = lowerPath(e["path_contains"].get<std::string>());
					r->pathContains.push_back(id);
				}
				if ((x.hasNifFilter = e.contains("nif_filter")))
					x.nifFilter = lowerPath(e["nif_filter"].get<std::string>());
				if ((x.hasRename = e.contains("rename")))
					x.rename = field("rename");
				for (int i = 0; i < 8; ++i)
					if (const std::string k = "match" + std::to_string(i + 1); e.contains(k)) {
						std::string m = lowerPath(e[k].get<std::string>());
						if (!m.empty() && !m.starts_with("textures\\"))
							m.insert(0, "textures\\");
						r->matchX[i][m].push_back(id);
					}
				x.del = isTrue(e, "delete");
				x.lockDiffuse = isTrue(e, "lock_diffuse"), x.lockNormal = isTrue(e, "lock_normal"), x.lockEmissive = isTrue(e, "lock_emissive");
				x.lockParallax = isTrue(e, "lock_parallax"), x.lockCubemap = isTrue(e, "lock_cubemap"), x.lockRmaos = isTrue(e, "lock_rmaos");
				x.lockCnr = isTrue(e, "lock_cnr"), x.lockSubsurface = isTrue(e, "lock_subsurface");
				x.emissive = boolOf(e, "emissive"), x.parallax = boolOf(e, "parallax");
				if (auto it = e.find("cubemap"); it != e.end() && it->is_string())
					x.cubemap = lowerPath(it->get<std::string>());
				x.coatNormal = isTrue(e, "coat_normal");
				if (auto it = e.find("fuzz"); it != e.end() && it->is_object())
					x.fuzzTexture = isTrue(*it, "texture");
				x.subsurface = isTrue(e, "subsurface_foliage") || isTrue(e, "subsurface") || isTrue(e, "coat_diffuse");
				x.roughnessScale = numberOf(e, "roughness_scale"), x.specularLevel = numberOf(e, "specular_level");
				x.subsurfaceOpacity = numberOf(e, "subsurface_opacity");
				if (auto it = e.find("subsurface_color"); it != e.end() && it->is_array() && it->size() >= 3 &&
					std::ranges::all_of(*it, [](const json& v) { return v.is_number(); }))
					x.subsurfaceColor = {(*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>()};
				if (boolOf(e, "subsurface_foliage") || boolOf(e, "subsurface"))
					x.shinesThrough = isTrue(e, "subsurface_foliage") || isTrue(e, "subsurface");
				for (int i = 0; i < 8; ++i)
					if (auto it = e.find("slot" + std::to_string(i + 1)); it != e.end() && it->is_string()) {
						std::string s = lowerPath(it->get<std::string>());
						if (!s.empty() && !s.starts_with("textures\\"))
							s.insert(0, "textures\\");
						x.slot[i] = std::move(s);
					}
				r->entries.push_back(std::move(x));
			}
		}
		rules_ = std::move(r);
	});
	return *rules_;
}

size_t PbrPatcher::configs() const { return rules_ ? rules_->configs.size() : 0; }
size_t PbrPatcher::entries() const { return rules_ ? rules_->entries.size() : 0; }

bool PbrPatcher::patchable(std::string_view meshPath) const
{
	const std::string p = lowerPath(meshPath);
	if (!allowlist_.empty() && std::ranges::none_of(allowlist_, [&](const std::string& w) { return wildcard(w, p); }))
		return false;
	return std::ranges::none_of(blocklist_, [&](const std::string& w) { return wildcard(w, p); });
}

// PGPatcher's rank of the mod a file comes from (higher first). None when that mod's matches
// are skipped: disabled in PGLite's mod rules, or not in them yet and shipping no shader
// (PGLite enables a new mod only when it brings PBR, parallax or complex material textures;
// a config's mod does). Files of no mod (the game's own) rank below every mod.
std::optional<int64_t> PbrPatcher::rankOf(const Rules& r, std::string_view file, bool shipsShader) const
{
	const auto m = assets_.mod(file);
	if (!m)
		return std::numeric_limits<int64_t>::min();
	const auto it = r.modRules.find(lowerPath(m->name));
	const bool known = it != r.modRules.end();
	if (!(known ? it->second.enabled : shipsShader))
		return std::nullopt;
	if (looseOrder_)  // PGLite numbers the enabled mods in MO2 order
		return -static_cast<int64_t>(m->rank);
	// PGPatcher's own order; mods new to it go above the rest.
	return known ? int64_t{it->second.priority} : int64_t{std::numeric_limits<int32_t>::max()} - m->rank;
}

PbrPatcher::Result PbrPatcher::apply(std::array<std::string, 9>& slots, bool lighting, std::string_view meshPath, nif::Material::Pbr* surface) const
{
	const Rules& r = rules();
	std::array<std::string, 9> old;
	for (size_t i = 0; i < 9; ++i)
		old[i] = texturesPath(slots[i]);

	// Search prefixes: the diffuse without extension, the normal without its suffix too, both
	// with textures\pbr\ read as textures\ (a mesh patched earlier matches the same configs).
	auto unPbr = [](std::string s) { return s.starts_with("textures\\pbr\\") ? "textures\\" + s.substr(13) : s; };
	const std::string diffuse = old[0].empty() ? std::string() : unPbr(stripExtension(old[0]));
	const std::string normal = old[1].empty() ? std::string() : unPbr(texBase(old[1], 1));
	const std::string filterPath = lowerPath(meshPath);

	std::map<uint32_t, std::string> matched;  // entry -> matched path (the first insertion stays, as in PGLib)
	auto insert = [&](uint32_t id, const std::string& texName) {
		const Entry& e = r.entries[id];
		if (e.hasNifFilter && !icontains(filterPath, e.nifFilter))
			return;
		std::string texPath = texName;
		if (texPath.starts_with("textures\\") && !texPath.starts_with("textures\\pbr\\"))
			texPath.replace(0, 9, "textures\\pbr\\");
		std::string field = e.matchField.empty() ? texPath : e.matchField;
		texPath.erase(texPath.size() - std::min(field.size(), texPath.size()));
		if (e.hasRename && !iequalsPath(e.rename, field))
			field = e.rename;
		matched.try_emplace(id, lowerPath(texPath + field));
	};
	// Entries whose path is a suffix of the prefix, at a folder boundary.
	auto bySuffix = [&](const std::unordered_map<std::string, std::vector<uint32_t>>& map, const std::string& prefix) {
		if (prefix.empty() || map.empty())
			return;
		std::vector<uint32_t> ids;
		for (size_t p = prefix.find('\\'); p != std::string::npos; p = prefix.find('\\', p + 1))
			if (auto it = map.find(prefix.substr(p)); it != map.end())
				ids.insert(ids.end(), it->second.begin(), it->second.end());
		std::ranges::sort(ids);
		for (uint32_t id : ids)
			insert(id, prefix);
	};
	bySuffix(r.normalSuffix, normal);
	bySuffix(r.diffuseSuffix, diffuse);
	for (uint32_t id : r.pathContains)
		if (icontains(diffuse, r.entries[id].pathContains))
			insert(id, diffuse);
	for (size_t i = 0; i < 8; ++i)
		if (!old[i].empty())
			if (auto it = r.matchX[i].find(old[i]); it != r.matchX[i].end())
				for (uint32_t id : it->second)
					insert(id, texBase(old[i], i));
	if (matched.empty())
		return Result::Unchanged;

	auto patchSlots = [&](std::array<std::string, 9>& s, const Entry& e, const std::string& m) {
		if (!e.lockDiffuse)
			s[0] = m + ".dds";
		if (!e.lockNormal)
			s[1] = m + "_n.dds";
		if (e.emissive && !e.lockEmissive)
			s[2] = *e.emissive ? m + "_g.dds" : std::string();
		if (e.parallax && !e.lockParallax)
			s[3] = *e.parallax ? m + "_p.dds" : std::string();
		s[4] = e.cubemap && !e.lockCubemap ? *e.cubemap : std::string();
		if (!e.lockRmaos)
			s[5] = m + "_rmaos.dds";
		if (!e.lockCnr)
			s[6] = e.fuzzTexture ? m + "_f.dds" : e.coatNormal ? m + "_cnr.dds" : std::string();
		if (!e.lockSubsurface)
			s[7] = e.subsurface ? m + "_s.dds" : std::string();
		for (size_t i = 0; i < 8; ++i)
			if (e.slot[i])
				s[i] = *e.slot[i];
	};

	// One candidate per config file; its entries apply in config order. A candidate whose new
	// slots name a missing texture is dropped (PGLite checks paths).
	std::map<uint32_t, std::vector<uint32_t>> byConfig;
	for (auto& [id, path] : matched)
		byConfig[r.entries[id].config].push_back(id);
	const std::vector<uint32_t>* best = nullptr;
	bool bestDeletes = false;
	int64_t bestRank = 0;
	std::array<std::string, 9> bestSlots;
	for (auto& [config, ids] : byConfig) {
		if (!r.configs[config].rank)  // its mod is disabled in PGLite
			continue;
		const bool deletes = std::ranges::any_of(ids, [&](uint32_t id) { return r.entries[id].del; });
		std::array<std::string, 9> s = old;
		if (!deletes) {
			for (uint32_t id : ids)
				patchSlots(s, r.entries[id], matched.at(id));
			if (std::ranges::any_of(s, [&](const std::string& t) { return !t.empty() && !assets_.stamp(t); }))
				continue;
		}
		// PGPatcher::sortMatches: the mod of higher rank, then the config path A-Z (configs are
		// in path order, so the first of equal rank stays).
		if (best && *r.configs[config].rank <= bestRank)
			continue;
		best = &ids, bestDeletes = deletes, bestSlots = s, bestRank = *r.configs[config].rank;
	}
	if (!best)
		return Result::Unchanged;
	// The shape's own diffuse and normal are matches too (PGPatcher's Default patcher, which
	// changes nothing): when the mod of either outranks the config's, the shape keeps its
	// textures. On equal rank TruePBR wins (the better shader).
	for (size_t i = 0; i < 2; ++i)
		if (!old[i].empty() && assets_.stamp(old[i]))
			if (const auto rank = rankOf(r, old[i], false); rank && *rank > bestRank)
				return Result::Unchanged;
	if (bestDeletes) {
		// Entries before the delete still apply; the shape is gone after it either way.
		return Result::Deleted;
	}
	if (!lighting)
		return Result::Unchanged;
	if (bestSlots == old)
		return Result::Unchanged;
	slots = bestSlots;
	if (surface) {
		*surface = {};
		for (uint32_t id : *best) {
			const Entry& e = r.entries[id];
			surface->roughnessScale = e.roughnessScale.value_or(surface->roughnessScale);
			surface->specularLevel = e.specularLevel.value_or(surface->specularLevel);
			surface->subsurface = e.shinesThrough.value_or(surface->subsurface);
			surface->subsurfaceColor = e.subsurfaceColor.value_or(surface->subsurfaceColor);
			surface->subsurfaceOpacity = e.subsurfaceOpacity.value_or(surface->subsurfaceOpacity);
		}
	}
	return Result::Patched;
}

bool PbrPatcher::apply(std::vector<nif::Mesh>& meshes, std::string_view meshPath) const
{
	if (!patchable(meshPath))
		return false;
	bool changed = false;
	std::erase_if(meshes, [&](nif::Mesh& m) {
		const auto res = apply(m.material.textures, m.material.shader == nif::Material::Shader::Lighting, meshPath, &m.material.pbr);
		changed |= res != Result::Unchanged;
		return res == Result::Deleted;
	});
	return changed;
}

}
