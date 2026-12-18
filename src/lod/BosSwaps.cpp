#include "BosSwaps.h"
#include "FormSpecs.h"

#include "util/Hash.h"
#include "util/Text.h"

#include <algorithm>
#include <charconv>
#include <cmath>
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

	struct FormRule {
		uint32_t origBase = 0;
		uint32_t newBase = 0;  // 0: transform only
		TransformOverride xform;
		std::vector<uint32_t> includeLocs, excludeLocs;
		std::vector<uint32_t> includeWorlds, excludeWorlds;
		bool unresolvableFilter = false;
	};
}

uint64_t bosSwapsKey(const vfs::AssetSource& assets)
{
	Fnv h;
	h.add(1);  // BOS parser version
	for (const auto& f : swapIniFiles(assets))
		h.str(f).add(assets.stamp(f));
	return h.h;
}

BosStats applyBosSwaps(world::WorldModel& model, const esp::LoadOrder& lo, const vfs::AssetSource& assets)
{
	BosStats st;
	const auto files = swapIniFiles(assets);
	if (files.empty())
		return st;
	st.files = files.size();

	const FormSpecs res(model, lo);

	// Fast lookup of every placement across all worlds by FormID (for [References]/[Transforms]).
	std::unordered_map<uint32_t, world::Placement*> refById;
	for (auto& [wid, w] : model.worlds)
		for (auto& [rid, p] : w.refs)
			refById.emplace(rid, &p);

	std::vector<FormRule> formRules;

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
						for (auto f : splitTrimmed(parts[1], ',')) {
							if (f.empty())
								continue;
							const bool neg = f.front() == '-';
							if (neg) f.erase(0, 1);
							bool isWorld = false;
							const uint32_t fid = res.resolveFilter(f, isWorld);
							if (!fid) {
								if (!neg)
									secTemplate.unresolvableFilter = true;  // e.g. interior cell/region filter: skip safely
								continue;
							}
							if (isWorld)
								(neg ? secTemplate.excludeWorlds : secTemplate.includeWorlds).push_back(fid);
							else
								(neg ? secTemplate.excludeLocs : secTemplate.includeLocs).push_back(fid);
						}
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
				world::Placement& p = *rit->second;

				if (sec == Section::Transforms || looksLikeTransforms(cols[1])) {
					const auto ov = parseTransforms(cols[1]);
					if (ov.hasRandom) {
						++st.skippedRandom;
						continue;
					}
					if (ov.any()) {
						applyTransform(p, ov);
						++st.transforms;
					}
				} else {
					if (cols[1].find(',') != std::string::npos) {
						++st.skippedRandom;
						continue;  // random pool
					}
					const uint32_t newBase = res.resolveBase(cols[1]);
					if (newBase) {
						// 0x3B (XMarker) or any marker base removes the object cleanly.
						if (newBase == 0x3Bu)
							p.flags |= esp::RecFlag::Deleted;
						else
							p.base = newBase;
						++st.refSwaps;
					}
					if (cols.size() >= 3 && looksLikeTransforms(cols[2])) {
						const auto ov = parseTransforms(cols[2]);
						if (!ov.hasRandom && ov.any()) {
							applyTransform(p, ov);
							++st.transforms;
						}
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
				if (!origBase)
					continue;
				FormRule rule = secTemplate;
				rule.origBase = origBase;
				if (looksLikeTransforms(cols[1])) {
					rule.xform = parseTransforms(cols[1]);
				} else {
					if (!iequals(cols[1], "NONE")) {
						rule.newBase = res.resolveBase(cols[1]);
						if (!rule.newBase)
							continue;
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

	if (formRules.empty())
		return st;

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
			const auto lit = w.cellLocations.find(cellKey(c[0], c[1]));
			const uint32_t cellLoc = lit != w.cellLocations.end() ? lit->second : 0;

			// Later rules override earlier ones (BOS order); apply last matching rule.
			const FormRule* winner = nullptr;
			for (const FormRule* r : rit->second) {
				if (!r->excludeWorlds.empty() && std::ranges::contains(r->excludeWorlds, wid))
					continue;
				if (!r->excludeLocs.empty() && cellLoc && locInSet(cellLoc, r->excludeLocs))
					continue;
				if (!r->includeWorlds.empty() && !std::ranges::contains(r->includeWorlds, wid))
					continue;
				if (!r->includeLocs.empty() && (!cellLoc || !locInSet(cellLoc, r->includeLocs)))
					continue;
				winner = r;
			}
			if (!winner)
				continue;
			if (winner->newBase) {
				if (winner->newBase == 0x3Bu)
					p.flags |= esp::RecFlag::Deleted;
				else
					p.base = winner->newBase;
				++st.formSwaps;
			}
			if (winner->xform.any()) {
				applyTransform(p, winner->xform);
				++st.transforms;
			}
		}
	}
	return st;
}

}
