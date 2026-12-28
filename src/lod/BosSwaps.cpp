#include "BosSwaps.h"

#include "util/Files.h"
#include "util/Hash.h"
#include "util/Text.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <fstream>
#include <numbers>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::lod {

namespace {
	constexpr float kDegToRad = static_cast<float>(std::numbers::pi / 180.0);

	uint64_t cellKey(int32_t x, int32_t y)
	{
		return (uint64_t{static_cast<uint32_t>(x)} << 32) | static_cast<uint32_t>(y);
	}

	std::vector<std::string> swapIniFiles(const vfs::AssetSource& assets)
	{
		std::vector<std::string> files;
		assets.listFiles("", [&](const std::string& p) {
			if (p.find('\\') == std::string::npos && p.ends_with("_swap.ini"))
				files.push_back(p);
		});
		std::ranges::sort(files);
		return files;
	}

	std::string trim(std::string_view s)
	{
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
			s.remove_prefix(1);
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
			s.remove_suffix(1);
		return std::string(s);
	}

	bool parseFloat(std::string_view s, float& out)
	{
		const std::string t = trim(s);
		if (t.empty() || t.find('/') != std::string::npos)
			return false;  // slash range = random
		char* end = nullptr;
		out = std::strtof(t.c_str(), &end);
		return end && *end == '\0' && std::isfinite(out);
	}

	bool parseVec3(std::string_view s, std::array<float, 3>& out)
	{
		const auto parts = splitTrimmed(s, ',');
		if (parts.size() != 3)
			return false;
		return parseFloat(parts[0], out[0]) && parseFloat(parts[1], out[1]) && parseFloat(parts[2], out[2]);
	}

	struct TransformOverride {
		std::optional<std::array<float, 3>> posA, posR;
		std::optional<std::array<float, 3>> rotA, rotR;
		std::optional<float> scaleMul, scaleAbs;
		bool hasRandom = false;
		bool any() const { return posA || posR || rotA || rotR || scaleMul || scaleAbs; }
	};

	// Parses BOS transform list: "posA(x,y,z),rotR(a,b,c),scale(1.2)" (splits at top-level commas).
	TransformOverride parseTransforms(std::string_view text)
	{
		TransformOverride ov;
		const std::string t = trim(text);
		if (t.empty() || iequals(t, "NONE"))
			return ov;
		size_t start = 0;
		int depth = 0;
		auto processItem = [&](std::string_view item) {
			const std::string s = trim(item);
			if (s.empty())
				return;
			const size_t lp = s.find('('), rp = s.rfind(')');
			if (lp == std::string::npos || rp == std::string::npos || rp <= lp)
				return;
			const std::string fn = lower(trim(std::string_view(s).substr(0, lp)));
			const std::string_view arg = std::string_view(s).substr(lp + 1, rp - lp - 1);
			if (arg.find('/') != std::string_view::npos) {
				ov.hasRandom = true;
				return;
			}
			std::array<float, 3> v{};
			float fv = 0;
			if (fn == "posa" && parseVec3(arg, v))
				ov.posA = v;
			else if (fn == "posr" && parseVec3(arg, v))
				ov.posR = v;
			else if (fn == "rota" && parseVec3(arg, v))
				ov.rotA = {v[0] * kDegToRad, v[1] * kDegToRad, v[2] * kDegToRad};
			else if (fn == "rotr" && parseVec3(arg, v))
				ov.rotR = {v[0] * kDegToRad, v[1] * kDegToRad, v[2] * kDegToRad};
			else if (fn == "scale" && parseFloat(arg, fv) && fv > 0.0f)
				ov.scaleMul = fv;
			else if (fn == "scalea" && parseFloat(arg, fv) && fv > 0.0f)
				ov.scaleAbs = fv > 10.0f ? fv / 100.0f : fv;
		};
		for (size_t i = 0; i <= t.size(); ++i) {
			const char c = i < t.size() ? t[i] : ',';
			if (c == '(') ++depth;
			else if (c == ')') --depth;
			else if (c == ',' && depth == 0) {
				processItem(std::string_view(t).substr(start, i - start));
				start = i + 1;
			}
		}
		return ov;
	}

	bool looksLikeTransforms(std::string_view s)
	{
		const std::string l = lower(trim(s));
		return l.find("posa(") != std::string::npos || l.find("posr(") != std::string::npos ||
			l.find("rota(") != std::string::npos || l.find("rotr(") != std::string::npos ||
			l.find("scale(") != std::string::npos || l.find("scalea(") != std::string::npos;
	}

	// Returns false if a chance(...) directive is non-deterministic (<100% or chanceR/chanceC).
	bool isDeterministicChance(std::string_view s)
	{
		const std::string l = lower(trim(s));
		if (l.empty() || l == "none")
			return true;
		if (l.find("chance") == std::string::npos)
			return true;
		// chanceS(100) / chance(100) are deterministic; anything else (chanceR, <100) is not.
		if (l.find("chancer(") != std::string::npos || l.find("chancec(") != std::string::npos)
			return false;
		const size_t lp = l.find('('), rp = l.find(')', lp == std::string::npos ? 0 : lp);
		if (lp == std::string::npos || rp == std::string::npos)
			return false;
		float pct = 0;
		return parseFloat(std::string_view(l).substr(lp + 1, rp - lp - 1), pct) && pct >= 100.0f;
	}

	// In Skyrim, Base Object Swapper hooks a reference when its owning cell loads. A posA(...)
	// moving a ref >2 cells horizontally (beyond uGridsToLoad=5 radius) or >2 cells upward into the
	// sky cannot appear at the destination in-game; it indicates a wrong-plugin or wrong-worldspace
	// FormID typo in a _SWAP.ini (e.g. ~Skyrim.esm instead of ~Dragonborn.esm). Sinking straight
	// downward (dz < 0) at the same XY is allowed (the common UDR-safe hide pattern).
	constexpr float kMaxPosADelta = 8192.0f;  // 2 cells

	bool isCrossCellPosA(const world::Placement& p, const TransformOverride& ov)
	{
		if (!ov.posA)
			return false;
		const float dx = (*ov.posA)[0] - p.pos[0];
		const float dy = (*ov.posA)[1] - p.pos[1];
		const float dz = (*ov.posA)[2] - p.pos[2];
		return std::hypot(dx, dy) > kMaxPosADelta || dz > kMaxPosADelta;
	}

	void applyTransform(world::Placement& p, const TransformOverride& ov)
	{
		if (ov.posA) p.pos = *ov.posA;
		if (ov.posR)
			for (int k = 0; k < 3; ++k) p.pos[k] += (*ov.posR)[k];
		if (ov.rotA) p.rot = *ov.rotA;
		if (ov.rotR)
			for (int k = 0; k < 3; ++k) p.rot[k] += (*ov.rotR)[k];
		if (ov.scaleAbs) p.scale = *ov.scaleAbs;
		if (ov.scaleMul) p.scale *= *ov.scaleMul;
	}

	struct Resolver {
		enum class FilterKind { None, World, Location, Region };

		std::unordered_map<std::string, size_t> pluginByName;
		std::unordered_map<std::string, uint32_t> baseByEdid;
		std::unordered_map<std::string, uint32_t> locByEdid;
		std::unordered_map<std::string, uint32_t> regnByEdid;
		std::unordered_map<std::string, uint32_t> worldByEdid;
		const world::WorldModel& model;
		const esp::LoadOrder& lo;

		Resolver(const world::WorldModel& m, const esp::LoadOrder& loadOrder) : model(m), lo(loadOrder)
		{
			for (size_t i = 0; i < lo.size(); ++i)
				pluginByName.emplace(lower(lo.entry(i).plugin.name()), i);
			for (const auto& [id, b] : m.bases)
				if (!b.editorId.empty())
					baseByEdid.emplace(lower(b.editorId), id);
			for (const auto& [id, l] : m.locations)
				if (!l.editorId.empty())
					locByEdid.emplace(lower(l.editorId), id);
			for (const auto& [id, edid] : m.regions)
				if (!edid.empty())
					regnByEdid.emplace(lower(edid), id);
			for (const auto& [id, w] : m.worlds)
				if (!w.editorId.empty())
					worldByEdid.emplace(lower(w.editorId), id);
		}

		uint32_t resolvePluginForm(std::string_view spec) const
		{
			const size_t tilde = spec.find('~');
			if (tilde == std::string_view::npos)
				return 0;
			std::string hex = trim(spec.substr(0, tilde));
			const std::string plug = lower(trim(spec.substr(tilde + 1)));
			if (hex.starts_with("0x") || hex.starts_with("0X"))
				hex.erase(0, 2);
			uint32_t local = 0;
			const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), local, 16);
			if (ec != std::errc{} || ptr != hex.data() + hex.size())
				return 0;
			const auto it = pluginByName.find(plug);
			if (it == pluginByName.end())
				return 0;
			const auto& e = lo.entry(it->second);
			if (e.plugin.isLight())
				return (0xFE000000u | (uint32_t(e.slot) << 12) | (local & 0xFFFu));
			return (uint32_t(e.slot) << 24) | (local & 0xFFFFFFu);
		}

		static uint64_t parseFormKey(std::string_view spec)
		{
			const size_t tilde = spec.find('~');
			if (tilde == std::string_view::npos)
				return 0;
			std::string hex = trim(spec.substr(0, tilde));
			const std::string plug = lower(trim(spec.substr(tilde + 1)));
			if (plug.empty())
				return 0;
			if (hex.starts_with("0x") || hex.starts_with("0X"))
				hex.erase(0, 2);
			uint32_t local = 0;
			const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), local, 16);
			if (ec != std::errc{} || ptr != hex.data() + hex.size())
				return 0;
			return Fnv{Fnv{}.str(plug).h}.add(local & 0xFFFFFFu).h;
		}

		uint32_t resolveBase(std::string_view spec) const
		{
			const std::string t = trim(spec);
			if (t.empty() || iequals(t, "NONE"))
				return 0;
			if (t.find('~') != std::string::npos)
				return resolvePluginForm(t);
			const auto it = baseByEdid.find(lower(t));
			return it != baseByEdid.end() ? it->second : 0;
		}

		uint32_t resolveRef(std::string_view spec) const
		{
			const std::string t = trim(spec);
			return t.find('~') != std::string::npos ? resolvePluginForm(t) : 0;
		}

		uint32_t resolveFilter(std::string_view spec, FilterKind& kindOut) const
		{
			kindOut = FilterKind::None;
			const std::string t = trim(spec);
			if (t.empty())
				return 0;
			if (t.find('~') != std::string::npos) {
				const uint32_t id = resolvePluginForm(t);
				if (!id)
					return 0;
				if (model.worlds.contains(id)) {
					kindOut = FilterKind::World;
					return id;
				}
				if (model.regions.contains(id)) {
					kindOut = FilterKind::Region;
					return id;
				}
				if (model.locations.contains(id)) {
					kindOut = FilterKind::Location;
					return id;
				}
				return 0;
			}
			const std::string l = lower(t);
			if (const auto wit = worldByEdid.find(l); wit != worldByEdid.end()) {
				kindOut = FilterKind::World;
				return wit->second;
			}
			if (const auto rit = regnByEdid.find(l); rit != regnByEdid.end()) {
				kindOut = FilterKind::Region;
				return rit->second;
			}
			if (const auto lit = locByEdid.find(l); lit != locByEdid.end()) {
				kindOut = FilterKind::Location;
				return lit->second;
			}
			return 0;
		}
	};

	struct FormRule {
		uint32_t origBase = 0;
		uint32_t newBase = 0;  // 0: transform only
		TransformOverride xform;
		std::vector<uint32_t> includeLocs, excludeLocs;
		std::vector<uint32_t> includeRegions, excludeRegions;
		std::vector<uint32_t> includeWorlds, excludeWorlds;
		bool unresolvableFilter = false;
	};
	constexpr std::string_view kBosCacheHeader = "bos 2";
	constexpr uint64_t kBosKeyVersion = 2;

	std::filesystem::path bosHashesPath(const std::filesystem::path& out)
	{
		return pathBelow(out, "lodlite\\bos.hashes");
	}

	// Hashes only the normalized deterministic BOS rules (same sections & filters applyBosSwaps uses):
	// ignores mtime, UTF-8 BOM, comments, blank lines, whitespace, unknown sections, and randomized lines.
	uint64_t hashDeterministicBosText(std::string_view raw)
	{
		if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
			static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF)
			raw.remove_prefix(3);

		Fnv h;
		h.add(kBosKeyVersion);
		enum class Section { None, References, Transforms, Forms };
		Section sec = Section::None;

		size_t pos = 0;
		while (pos <= raw.size()) {
			size_t nl = raw.find('\n', pos);
			if (nl == std::string_view::npos)
				nl = raw.size();
			std::string_view line = raw.substr(pos, nl - pos);
			pos = nl + 1;
			if (!line.empty() && line.back() == '\r')
				line.remove_suffix(1);
			if (const size_t semi = line.find(';'); semi != std::string_view::npos)
				line = line.substr(0, semi);
			const std::string t = trim(line);
			if (t.empty())
				continue;

			if (t.front() == '[' && t.back() == ']') {
				const std::string hdr = trim(std::string_view(t).substr(1, t.size() - 2));
				const auto parts = splitTrimmed(hdr, '|');
				const std::string kind = parts.empty() ? std::string{} : lower(parts[0]);
				sec = Section::None;
				if (kind == "references") {
					sec = Section::References;
					h.add(1u).str("references");
				} else if (kind == "transforms") {
					sec = Section::Transforms;
					h.add(1u).str("transforms");
				} else if (kind == "forms") {
					sec = Section::Forms;
					h.add(1u).str("forms");
					if (parts.size() >= 2 && !parts[1].empty())
						h.str(lower(parts[1]));
				}
				continue;
			}
			if (sec == Section::None)
				continue;

			const auto cols = splitTrimmed(t, '|');
			if (cols.size() < 2)
				continue;
			bool det = true;
			for (size_t k = 2; k < cols.size(); ++k)
				if (!isDeterministicChance(cols[k]))
					det = false;
			if (!det)
				continue;

			if (sec == Section::Transforms || looksLikeTransforms(cols[1])) {
				if (parseTransforms(cols[1]).hasRandom)
					continue;
			} else {
				if (cols[1].find(',') != std::string::npos)
					continue;  // randomized pool
				if (cols.size() >= 3 && looksLikeTransforms(cols[2]) && parseTransforms(cols[2]).hasRandom)
					continue;
			}

			h.add(2u).add(cols.size());
			for (const auto& c : cols)
				h.str(lower(c));
		}
		return h.h;
	}
}

BosKeyResult bosSwapsKeyWithCache(const vfs::AssetSource& assets, const std::filesystem::path& out)
{
	BosKeyResult res;
	std::unordered_map<std::string, std::pair<uint64_t, uint64_t>> cached;  // file -> {stamp, content}
	bool hadCache = false;
	if (!out.empty()) {
		std::ifstream in(bosHashesPath(out));
		if (std::string hdr; std::getline(in, hdr) && hdr == kBosCacheHeader) {
			hadCache = true;
			uint64_t st = 0, content = 0;
			std::string line;
			while (in >> std::hex >> st >> content) {
				std::string file;
				std::getline(in >> std::ws, file);
				if (!file.empty())
					cached.emplace(std::move(file), std::pair{st, content});
			}
		}
	}

	const auto files = swapIniFiles(assets);
	Fnv h;
	h.add(kBosKeyVersion);
	std::unordered_set<std::string> present;
	present.reserve(files.size());
	for (const auto& f : files) {
		present.insert(f);
		const uint64_t st = assets.stamp(f);
		uint64_t content = 0;
		const auto it = cached.find(f);
		if (it != cached.end() && it->second.first == st) {
			content = it->second.second;
		} else {
			res.cacheStale = true;
			if (const auto bytes = assets.read(f))
				content = hashDeterministicBosText(std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
			if (hadCache) {
				if (it == cached.end())
					res.changedFiles.push_back(f + " (added)");
				else if (it->second.second != content)
					res.changedFiles.push_back(f + " (modified)");
			}
		}
		res.files.push_back({f, st, content});
		h.str(f).add(content);
	}
	if (hadCache) {
		for (const auto& [f, _] : cached)
			if (!present.contains(f)) {
				res.cacheStale = true;
				res.changedFiles.push_back(f + " (removed)");
			}
		std::ranges::sort(res.changedFiles);
	} else if (!out.empty()) {
		res.cacheStale = true;
	}
	res.key = h.h;
	return res;
}

void saveBosHashes(const std::filesystem::path& out, const std::vector<BosFileHash>& files)
{
	if (out.empty())
		return;
	std::string text = std::format("{}\n", kBosCacheHeader);
	for (const auto& f : files)
		std::format_to(std::back_inserter(text), "{:016x} {:016x} {}\n", f.stamp, f.content, f.file);
	replaceFile(bosHashesPath(out), text);
}

uint64_t bosSwapsKey(const vfs::AssetSource& assets)
{
	return bosSwapsKeyWithCache(assets, {}).key;
}

BosStats applyBosSwaps(world::WorldModel& model, const esp::LoadOrder& lo, const vfs::AssetSource& assets)
{
	BosStats st;
	const auto files = swapIniFiles(assets);
	if (files.empty())
		return st;
	st.files = files.size();

	const Resolver res(model, lo);

	// Fast lookup of every placement across all worlds by FormID (for [References]/[Transforms]).
	std::unordered_map<uint32_t, std::pair<world::Worldspace*, world::Placement*>> refById;
	for (auto& [wid, w] : model.worlds)
		for (auto& [rid, p] : w.refs)
			refById.emplace(rid, std::pair{&w, &p});

	std::vector<FormRule> formRules;
	auto recordUnresolvedBase = [&](std::string_view spec) {
		const std::string t = trim(spec);
		if (t.empty() || iequals(t, "NONE") || looksLikeTransforms(t) || t.find(',') != std::string::npos)
			return;
		if (t.find('~') != std::string::npos) {
			if (const uint64_t fk = Resolver::parseFormKey(t))
				st.extraBaseKeys.push_back(fk);
		} else {
			st.extraBaseEdids.push_back(Fnv{}.str(lower(t)).h);
		}
	};
	auto finalizeExtras = [&]() {
		std::ranges::sort(st.extraBaseKeys);
		st.extraBaseKeys.erase(std::ranges::unique(st.extraBaseKeys).begin(), st.extraBaseKeys.end());
		std::ranges::sort(st.extraBaseEdids);
		st.extraBaseEdids.erase(std::ranges::unique(st.extraBaseEdids).begin(), st.extraBaseEdids.end());
		std::ranges::sort(st.extraRegionKeys);
		st.extraRegionKeys.erase(std::ranges::unique(st.extraRegionKeys).begin(), st.extraRegionKeys.end());
	};

	enum class Section { None, References, Transforms, Forms };
	for (const auto& file : files) {
		const auto bytes = assets.read(file);
		if (!bytes)
			continue;
		std::string text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
		if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
			text.erase(0, 3);

		Section sec = Section::None;
		FormRule secTemplate;
		std::istringstream in(text);
		for (std::string line; std::getline(in, line);) {
			if (const size_t semi = line.find(';'); semi != std::string::npos)
				line.resize(semi);
			const std::string t = trim(line);
			if (t.empty())
				continue;
			if (t.front() == '[' && t.back() == ']') {
				const std::string hdr = trim(std::string_view(t).substr(1, t.size() - 2));
				const auto parts = splitTrimmed(hdr, '|');
				const std::string kind = lower(parts[0]);
				sec = Section::None;
				secTemplate = {};
				if (kind == "references")
					sec = Section::References;
				else if (kind == "transforms")
					sec = Section::Transforms;
				else if (kind == "forms") {
					sec = Section::Forms;
					if (parts.size() >= 2 && !parts[1].empty()) {
						bool hasPositive = false;
						for (auto f : splitTrimmed(parts[1], ',')) {
							if (f.empty())
								continue;
							const bool neg = f.front() == '-';
							if (neg) f.erase(0, 1);
							else hasPositive = true;
							Resolver::FilterKind fk = Resolver::FilterKind::None;
							const uint32_t fid = res.resolveFilter(f, fk);
							if (!fid)
								continue;
							if (fk == Resolver::FilterKind::World)
								(neg ? secTemplate.excludeWorlds : secTemplate.includeWorlds).push_back(fid);
							else if (fk == Resolver::FilterKind::Region) {
								(neg ? secTemplate.excludeRegions : secTemplate.includeRegions).push_back(fid);
								if (const uint64_t rk = model.formKeys.of(fid))
									st.extraRegionKeys.push_back(rk);
							} else if (fk == Resolver::FilterKind::Location)
								(neg ? secTemplate.excludeLocs : secTemplate.includeLocs).push_back(fid);
						}
						// BOS positive comma-filters are OR: keep the rule whenever at least one
						// positive filter resolved, and skip safely only if none resolved (e.g.
						// interior cell-only filter).
						if (hasPositive && secTemplate.includeWorlds.empty() && secTemplate.includeLocs.empty() && secTemplate.includeRegions.empty())
							secTemplate.unresolvableFilter = true;
					}
				}
				continue;
			}
			if (sec == Section::None)
				continue;

			const auto cols = splitTrimmed(t, '|');
			if (cols.size() < 2)
				continue;

			// Check any trailing chance directive.
			bool det = true;
			for (size_t k = 2; k < cols.size(); ++k)
				if (!isDeterministicChance(cols[k]))
					det = false;
			if (!det) {
				++st.skippedRandom;
				continue;
			}

			if (sec == Section::References || sec == Section::Transforms) {
				const uint32_t refId = res.resolveRef(cols[0]);
				if (!refId)
					continue;
				const auto rit = refById.find(refId);
				if (rit == refById.end())
					continue;
				world::Worldspace& ownerWorld = *rit->second.first;
				world::Placement& p = *rit->second.second;

				if (sec == Section::Transforms || looksLikeTransforms(cols[1])) {
					const auto ov = parseTransforms(cols[1]);
					if (ov.hasRandom) {
						++st.skippedRandom;
						continue;
					}
					if (isCrossCellPosA(p, ov)) {
						++st.skippedCrossCell;
						if (st.sampleCrossCell.empty())
							st.sampleCrossCell = std::format("{} ({})", cols[0], file);
						continue;
					}
					if (ov.any()) {
						const auto oldPos = p.pos;
						applyTransform(p, ov);
						const float dx = oldPos[0] - p.pos[0], dy = oldPos[1] - p.pos[1], dz = oldPos[2] - p.pos[2];
						if (dx * dx + dy * dy + dz * dz > 32.0f * 32.0f)
							ownerWorld.replacedRefs.push_back({p.base, oldPos});
						++st.transforms;
					}
				} else {
					if (cols[1].find(',') != std::string::npos) {
						++st.skippedRandom;
						continue;  // random pool
					}
					TransformOverride ov;
					const bool hasXform = cols.size() >= 3 && looksLikeTransforms(cols[2]);
					if (hasXform) {
						ov = parseTransforms(cols[2]);
						if (isCrossCellPosA(p, ov)) {
							++st.skippedCrossCell;
							if (st.sampleCrossCell.empty())
								st.sampleCrossCell = std::format("{} ({})", cols[0], file);
							continue;  // wrong-plugin/worldspace ref target: skip both base swap and transform
						}
					}
					const uint32_t oldBase = p.base;
					const auto oldPos = p.pos;
					bool recordedReplaced = false;
					const uint32_t newBase = res.resolveBase(cols[1]);
					if (newBase) {
						if (const uint64_t oldKey = model.formKeys.of(p.base))
							st.extraBaseKeys.push_back(oldKey);
						if (newBase != p.base) {
							ownerWorld.replacedRefs.push_back({oldBase, oldPos});
							recordedReplaced = true;
						}
						// 0x3B (XMarker) or any marker base removes the object cleanly.
						if (newBase == 0x3Bu)
							p.flags |= esp::RecFlag::Deleted;
						else
							p.base = newBase;
						++st.refSwaps;
					} else {
						recordUnresolvedBase(cols[1]);
					}
					if (hasXform && !ov.hasRandom && ov.any()) {
						applyTransform(p, ov);
						const float dx = oldPos[0] - p.pos[0], dy = oldPos[1] - p.pos[1], dz = oldPos[2] - p.pos[2];
						if (!recordedReplaced && dx * dx + dy * dy + dz * dz > 32.0f * 32.0f)
							ownerWorld.replacedRefs.push_back({oldBase, oldPos});
						++st.transforms;
					}
				}
			} else if (sec == Section::Forms) {
				if (secTemplate.unresolvableFilter)
					continue;
				if (cols[1].find(',') != std::string::npos) {
					++st.skippedRandom;
					continue;  // randomized pool (e.g. Fencewoven03,B,C,D)
				}
				const uint32_t origBase = res.resolveBase(cols[0]);
				if (!origBase) {
					recordUnresolvedBase(cols[0]);
					recordUnresolvedBase(cols[1]);
					continue;
				}
				FormRule rule = secTemplate;
				rule.origBase = origBase;
				if (looksLikeTransforms(cols[1])) {
					rule.xform = parseTransforms(cols[1]);
				} else {
					if (!iequals(cols[1], "NONE")) {
						rule.newBase = res.resolveBase(cols[1]);
						if (!rule.newBase) {
							recordUnresolvedBase(cols[1]);
							continue;
						}
					}
					if (cols.size() >= 3 && looksLikeTransforms(cols[2]))
						rule.xform = parseTransforms(cols[2]);
				}
				if (rule.xform.hasRandom) {
					++st.skippedRandom;
					continue;
				}
				if (rule.newBase || rule.xform.any())
					formRules.push_back(std::move(rule));
			}
		}
	}

	if (formRules.empty()) {
		finalizeExtras();
		return st;
	}

	// Group FormRules by origBase for O(1) lookup per ref.
	std::unordered_map<uint32_t, std::vector<const FormRule*>> rulesByBase;
	for (const auto& r : formRules)
		rulesByBase[r.origBase].push_back(&r);

	// Location ancestor membership test (cached per location).
	auto locInSet = [&](uint32_t loc, const std::vector<uint32_t>& list) {
		for (int hops = 0; loc && hops < 16; ++hops) {
			if (std::ranges::contains(list, loc))
				return true;
			const auto it = model.locations.find(loc);
			if (it == model.locations.end() || it->second.parent == loc)
				break;
			loc = it->second.parent;
		}
		return false;
	};

	for (auto& [wid, w] : model.worlds) {
		for (auto& [rid, p] : w.refs) {
			if (p.flags & esp::RecFlag::Deleted)
				continue;
			const auto rit = rulesByBase.find(p.base);
			if (rit == rulesByBase.end())
				continue;
			const auto c = p.cell();
			const uint64_t ck = cellKey(c[0], c[1]);
			const auto lit = w.cellLocations.find(ck);
			const uint32_t cellLoc = lit != w.cellLocations.end() ? lit->second : 0;
			const auto rgit = w.cellRegions.find(ck);
			const std::vector<uint32_t>* cellRegs = rgit != w.cellRegions.end() ? &rgit->second : nullptr;

			// Later rules override earlier ones (BOS order); apply last matching rule.
			// Negated filters are AND-NOT; positive comma-separated filters are OR across
			// worlds, locations, and regions (matching po3_BaseObjectSwapper).
			const FormRule* winner = nullptr;
			for (const FormRule* r : rit->second) {
				if (!r->excludeWorlds.empty() && std::ranges::contains(r->excludeWorlds, wid))
					continue;
				if (!r->excludeLocs.empty() && cellLoc && locInSet(cellLoc, r->excludeLocs))
					continue;
				if (!r->excludeRegions.empty() && cellRegs &&
					std::ranges::any_of(*cellRegs, [&](uint32_t rg) { return std::ranges::contains(r->excludeRegions, rg); }))
					continue;
				const bool hasInclude = !r->includeWorlds.empty() || !r->includeLocs.empty() || !r->includeRegions.empty();
				if (hasInclude) {
					const bool matchWorld = !r->includeWorlds.empty() && std::ranges::contains(r->includeWorlds, wid);
					const bool matchLoc = !r->includeLocs.empty() && cellLoc && locInSet(cellLoc, r->includeLocs);
					const bool matchReg = !r->includeRegions.empty() && cellRegs &&
						std::ranges::any_of(*cellRegs, [&](uint32_t rg) { return std::ranges::contains(r->includeRegions, rg); });
					if (!matchWorld && !matchLoc && !matchReg)
						continue;
				}
				winner = r;
			}
			if (!winner)
				continue;
			if (isCrossCellPosA(p, winner->xform)) {
				++st.skippedCrossCell;
				continue;
			}
			const uint32_t oldBase = p.base;
			const auto oldPos = p.pos;
			bool recordedReplaced = false;
			if (winner->newBase) {
				if (const uint64_t oldKey = model.formKeys.of(p.base))
					st.extraBaseKeys.push_back(oldKey);
				if (winner->newBase != p.base) {
					w.replacedRefs.push_back({oldBase, oldPos});
					recordedReplaced = true;
				}
				if (winner->newBase == 0x3Bu)
					p.flags |= esp::RecFlag::Deleted;
				else
					p.base = winner->newBase;
				++st.formSwaps;
			}
			if (winner->xform.any()) {
				applyTransform(p, winner->xform);
				const float dx = oldPos[0] - p.pos[0], dy = oldPos[1] - p.pos[1], dz = oldPos[2] - p.pos[2];
				if (!recordedReplaced && dx * dx + dy * dy + dz * dz > 32.0f * 32.0f)
					w.replacedRefs.push_back({oldBase, oldPos});
				++st.transforms;
			}
		}
	}
	finalizeExtras();
	return st;
}

}
