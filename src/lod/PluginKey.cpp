#include "PluginKey.h"

#include "esp/Format.h"
#include "esp/Plugin.h"
#include "util/Files.h"
#include "util/Hash.h"
#include "util/Parallel.h"
#include "util/Text.h"
#include "world/Builder.h"
#include "world/LandWalk.h"
#include "world/Terrain.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	constexpr uint64_t kPluginKeyVersion = 2;
	constexpr std::array<char, 8> kFormsMagic{'L', 'O', 'D', 'F', 'R', 'M', '0', '2'};
	constexpr std::array<char, 8> kCacheMagic{'P', 'L', 'G', 'K', 'E', 'Y', '0', '3'};
	constexpr uint8_t kCellHasWater = 0x02;
	constexpr float kWaterDefault = 1e30f;

	fs::path lodFormsPath(const fs::path& out) { return pathBelow(out, "lodlite\\lod.forms"); }
	fs::path pluginCachePath(const fs::path& out) { return pathBelow(out, "lodlite\\plugins.cache"); }

	struct BinWriter {
		std::vector<uint8_t> b;
		template <class T>
		void put(const T& v)
		{
			const auto* p = reinterpret_cast<const uint8_t*>(&v);
			b.insert(b.end(), p, p + sizeof(T));
		}
		void str(std::string_view s)
		{
			put(static_cast<uint32_t>(s.size()));
			b.insert(b.end(), reinterpret_cast<const uint8_t*>(s.data()), reinterpret_cast<const uint8_t*>(s.data()) + s.size());
		}
		template <class T>
		void vec(const std::vector<T>& v)
		{
			put(static_cast<uint32_t>(v.size()));
			if (!v.empty()) {
				const auto* p = reinterpret_cast<const uint8_t*>(v.data());
				b.insert(b.end(), p, p + v.size() * sizeof(T));
			}
		}
	};

	struct BinReader {
		const std::vector<uint8_t>& b;
		size_t at = 0;
		bool ok = true;
		template <class T>
		T get()
		{
			T v{};
			if (!ok || at + sizeof(T) > b.size()) {
				ok = false;
				return v;
			}
			std::memcpy(&v, b.data() + at, sizeof(T));
			at += sizeof(T);
			return v;
		}
		std::string str()
		{
			const uint32_t n = get<uint32_t>();
			if (!ok || n > b.size() - at) {
				ok = false;
				return {};
			}
			std::string s(reinterpret_cast<const char*>(b.data() + at), n);
			at += n;
			return s;
		}
		template <class T>
		std::vector<T> vec()
		{
			const uint32_t n = get<uint32_t>();
			if (!ok || size_t(n) * sizeof(T) > b.size() - at) {
				ok = false;
				return {};
			}
			std::vector<T> v(n);
			if (n) {
				std::memcpy(v.data(), b.data() + at, size_t(n) * sizeof(T));
				at += size_t(n) * sizeof(T);
			}
			return v;
		}
	};

	bool isBaseGroup(esp::Sig label)
	{
		using esp::sig;
		switch (label) {
		case sig("STAT"):
		case sig("MSTT"):
		case sig("TREE"):
		case sig("ACTI"):
		case sig("FURN"):
		case sig("DOOR"):
		case sig("CONT"):
		case sig("FLOR"):
		case sig("LIGH"):
			return true;
		default:
			return false;
		}
	}

	std::optional<uint32_t> lookupGroup(const std::vector<std::pair<uint64_t, uint32_t>>& sorted, uint64_t key)
	{
		const auto it = std::lower_bound(sorted.begin(), sorted.end(), key,
			[](const auto& a, uint64_t k) { return a.first < k; });
		if (it != sorted.end() && it->first == key)
			return it->second;
		return std::nullopt;
	}

	void assignGroup(std::unordered_map<uint64_t, uint32_t>& map, uint64_t key, uint32_t group)
	{
		if (!key)
			return;
		auto [it, inserted] = map.emplace(key, group);
		if (!inserted && it->second != group)
			it->second = kGlobalFormGroup;
	}

	std::vector<std::pair<uint64_t, uint32_t>> sortedPairs(const std::unordered_map<uint64_t, uint32_t>& map)
	{
		std::vector<std::pair<uint64_t, uint32_t>> out(map.begin(), map.end());
		std::ranges::sort(out, {}, &std::pair<uint64_t, uint32_t>::first);
		return out;
	}

	// Same QUST VMAD object-ref extraction as world::Builder (returns raw file-local FormIDs).
	void extractQustVmadObjectRefs(std::span<const uint8_t> f, std::vector<uint32_t>& out)
	{
		using esp::rd;
		size_t o = 0;
		auto need = [&](size_t n) { return o + n <= f.size(); };
		auto readU8 = [&]() -> uint8_t { return f[o++]; };
		auto readU16 = [&]() -> uint16_t { uint16_t v = rd<uint16_t>(f, o); o += 2; return v; };
		auto readU32 = [&]() -> uint32_t { uint32_t v = rd<uint32_t>(f, o); o += 4; return v; };
		auto skipWStr = [&]() -> bool {
			if (!need(2)) return false;
			const uint16_t len = readU16();
			if (!need(len)) return false;
			o += len;
			return true;
		};
		auto readObjForm = [&](uint16_t objFormat) -> bool {
			if (!need(8)) return false;
			uint32_t formId = 0;
			if (objFormat == 2) {
				o += 4;
				formId = readU32();
			} else {
				formId = readU32();
				o += 4;
			}
			if (formId)
				out.push_back(formId);
			return true;
		};

		if (!need(6))
			return;
		const uint16_t version = readU16();
		const uint16_t objFormat = readU16();
		const uint16_t scriptCount = readU16();
		if (version < 4 || version > 6 || (objFormat != 1 && objFormat != 2))
			return;

		for (uint16_t s = 0; s < scriptCount; ++s) {
			if (!skipWStr())
				return;
			if (version >= 4) {
				if (!need(1)) return;
				++o;
			}
			if (!need(2))
				return;
			const uint16_t propCount = readU16();
			for (uint16_t p = 0; p < propCount; ++p) {
				if (!skipWStr() || !need(2))
					return;
				const uint8_t type = readU8();
				++o;
				switch (type) {
				case 1:
					if (!readObjForm(objFormat)) return;
					break;
				case 2:
					if (!skipWStr()) return;
					break;
				case 3:
				case 4:
					if (!need(4)) return;
					o += 4;
					break;
				case 5:
					if (!need(1)) return;
					o += 1;
					break;
				case 11: {
					if (!need(4)) return;
					const uint32_t n = readU32();
					for (uint32_t i = 0; i < n; ++i)
						if (!readObjForm(objFormat)) return;
					break;
				}
				case 12: {
					if (!need(4)) return;
					const uint32_t n = readU32();
					for (uint32_t i = 0; i < n; ++i)
						if (!skipWStr()) return;
					break;
				}
				case 13:
				case 14: {
					if (!need(4)) return;
					const uint32_t n = readU32();
					if (!need(size_t(n) * 4)) return;
					o += size_t(n) * 4;
					break;
				}
				case 15: {
					if (!need(4)) return;
					const uint32_t n = readU32();
					if (!need(n)) return;
					o += n;
					break;
				}
				default:
					return;
				}
			}
		}
	}

	uint64_t hashFloat(float v)
	{
		if (v == 0.0f)
			v = 0.0f;  // normalize -0.0f
		uint32_t u = 0;
		std::memcpy(&u, &v, sizeof(u));
		return u;
	}

	// State byte in activeLightByHash: 0 = not active, 1 = active non-light, 2 = active light.
	uint64_t computeMastersStateHash(const std::vector<uint64_t>& masterHashes,
		const std::unordered_map<uint64_t, uint8_t>& activeLightByHash)
	{
		Fnv h;
		h.add(masterHashes.size());
		for (uint64_t mh : masterHashes) {
			const auto it = activeLightByHash.find(mh);
			const uint8_t state = it == activeLightByHash.end() ? uint8_t{0} : it->second;
			h.add(mh).add(state);
		}
		return h.h;
	}

	PluginCacheEntry scanPlugin(const std::string& name, const fs::path& path, uint64_t stamp,
		const LodForms* forms, const std::unordered_map<uint64_t, uint8_t>& activeLightByHash)
	{
		using namespace esp;
		PluginCacheEntry out;
		out.plugin = name;
		out.stamp = stamp;

		auto plugin = Plugin::open(path, name, false);
		if (!plugin) {
			out.ownHashes.emplace_back(kGlobalFormGroup, Fnv{}.add(kPluginKeyVersion).str(lower(name)).add(stamp).h | 1);
			return out;
		}
		out.isMaster = plugin->isMasterFlagged();
		out.isLight = plugin->isLight();

		// Without lod.forms (first cold build or first upgrade from v1), use a conservative
		// fallback hash so WorldModel runs once and writes lod.forms.
		if (!forms) {
			out.ownHashes.emplace_back(kGlobalFormGroup, Fnv{}.add(kPluginKeyVersion).str(lower(name)).add(stamp).add(out.isMaster).add(out.isLight).h | 1);
			return out;
		}

		const auto& masters = plugin->masters();
		const size_t masterCount = masters.size();
		out.masterHashes.resize(masterCount, 0);
		std::vector<uint8_t> masterLoaded(masterCount, 0);
		std::vector<uint8_t> masterLight(masterCount, 0);
		for (size_t i = 0; i < masterCount; ++i) {
			const uint64_t mh = Fnv{}.str(lower(masters[i])).h;
			out.masterHashes[i] = mh;
			if (const auto it = activeLightByHash.find(mh); it != activeLightByHash.end()) {
				masterLoaded[i] = 1;
				masterLight[i] = it->second == 2 ? 1 : 0;
			}
		}
		out.mastersStateHash = computeMastersStateHash(out.masterHashes, activeLightByHash);
		const auto& masterHash = out.masterHashes;
		const uint64_t selfHash = Fnv{}.str(lower(name)).h;

		auto resolveKey = [&](uint32_t rawId) -> uint64_t {
			if (!rawId)
				return 0;
			const size_t top = rawId >> 24;
			if (top < masterCount) {
				if (!masterLoaded[top])
					return 0;
				return Fnv{masterHash[top]}.add(masterLight[top] ? (rawId & 0xFFFu) : (rawId & 0xFFFFFFu)).h;
			}
			return Fnv{selfHash}.add(out.isLight ? (rawId & 0xFFFu) : (rawId & 0xFFFFFFu)).h;
		};

		auto topFilter = [](Sig label) {
			return label == sig("WRLD") || label == sig("TXST") || label == sig("MATO") || label == sig("LTEX") ||
				label == sig("LCTN") || label == sig("QUST") || isBaseGroup(label);
		};

		std::unordered_map<uint32_t, uint32_t> worldGroupByLocal;
		std::unordered_map<uint32_t, uint64_t> worldKeyByLocal;
		std::unordered_map<uint32_t, std::array<int32_t, 2>> cellGrid;
		std::unordered_map<uint32_t, Fnv> ownByGroup;
		std::vector<uint32_t> qustBuf;

		plugin->walk(topFilter, [&](const RecordView& r, const WalkContext& ctx) {
			if (isBaseGroup(r.type) && ctx.topLabel == r.type) {
				const uint64_t key = resolveKey(r.formId);
				auto g = lookupGroup(forms->bases, key);
				if (!g && !forms->bosEdids.empty()) {
					bool matchedEdid = false;
					forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
						if (!matchedEdid && t == sig("EDID"))
							matchedEdid = std::ranges::binary_search(forms->bosEdids, Fnv{}.str(lower(zstr(f))).h);
					});
					if (matchedEdid)
						g = kGlobalFormGroup;
				}
				if (!g)
					return;
				Fnv h;
				h.add(r.type).add(r.flags);
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						h.add(t).str(zstr(f));
					else if (t == sig("MODL"))
						h.add(t).str(lowerPath(zstr(f)));
					else if (t == sig("MNAM") && r.type == sig("STAT") && f.size() >= 4 * 260) {
						h.add(t);
						for (size_t l = 0; l < 4; ++l)
							h.str(lowerPath(zstr(f.subspan(l * 260, 260))));
					} else if (t == sig("MODS") && f.size() >= 4) {
						h.add(t);
						const uint32_t n = rd<uint32_t>(f, 0);
						h.add(n);
						for (size_t o = 4, k = 0; k < n && o + 4 <= f.size(); ++k) {
							const size_t len = rd<uint32_t>(f, o), nm = o + 4, tail = nm + len;
							if (tail + 8 > f.size())
								break;
							const uint32_t txst = rd<uint32_t>(f, tail);
							const int32_t idx3d = rd<int32_t>(f, tail + 4);
							h.str(zstr(f.subspan(nm, len))).add(idx3d).add(resolveKey(txst));
							o = tail + 8;
						}
					} else if (t == sig("DNAM") && r.type == sig("STAT") && f.size() >= 8) {
						h.add(t).add(resolveKey(rd<uint32_t>(f, 4)));
					} else if (t == sig("OBND") && f.size() >= 12) {
						h.add(t).bytes(f.data(), 12);
					}
				});
				out.records.push_back({key, h.h, *g, 1});
			} else if (r.type == sig("TXST") && ctx.topLabel == r.type) {
				const uint64_t key = resolveKey(r.formId);
				const auto g = lookupGroup(forms->txsts, key);
				if (!g)
					return;
				Fnv h;
				h.add(r.type);
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						h.add(t).str(zstr(f));
					else if (t >= sig("TX00") && t <= sig("TX07") && (t & 0xFFFFFF) == (sig("TX00") & 0xFFFFFF))
						h.add(t).str(lowerPath(zstr(f)));
				});
				out.records.push_back({key, h.h, *g, 0});
			} else if (r.type == sig("MATO") && ctx.topLabel == r.type) {
				const uint64_t key = resolveKey(r.formId);
				const auto g = lookupGroup(forms->matos, key);
				if (!g)
					return;
				Fnv h;
				h.add(r.type);
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						h.add(t).str(zstr(f));
					else if (t == sig("MODL"))
						h.add(t).str(lowerPath(zstr(f)));
					else if (t == sig("DATA")) {
						const bool singlePass = f.size() >= 0x30 && rd<uint32_t>(f, 0x2C) != 0;
						const bool snowFlag = f.size() >= 0x34 && (rd<uint32_t>(f, 0x30) & 1) != 0;
						h.add(t).add(singlePass).add(snowFlag);
					}
				});
				out.records.push_back({key, h.h, *g, 0});
			} else if (r.type == sig("LTEX") && ctx.topLabel == r.type) {
				const uint64_t key = resolveKey(r.formId);
				const auto g = lookupGroup(forms->ltexs, key);
				if (!g)
					return;
				uint64_t txstKey = 0;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("TNAM") && f.size() >= 4)
						txstKey = resolveKey(rd<uint32_t>(f, 0));
				});
				out.records.push_back({key, Fnv{}.add(r.type).add(txstKey).h, *g, 0});
			} else if (r.type == sig("LCTN") && ctx.topLabel == r.type) {
				const uint64_t key = resolveKey(r.formId);
				const auto g = lookupGroup(forms->lctns, key);
				if (!g)
					return;
				Fnv h;
				h.add(r.type);
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						h.add(t).str(zstr(f));
					else if (t == sig("PNAM") && f.size() >= 4)
						h.add(t).add(resolveKey(rd<uint32_t>(f, 0)));
				});
				out.records.push_back({key, h.h, *g, 0});
			} else if (r.type == sig("QUST") && ctx.topLabel == r.type) {
				if (r.flags & RecFlag::Deleted)
					return;
				qustBuf.clear();
				forEachField(r.data(), [&](Sig ft, std::span<const uint8_t> f) {
					if (ft == sig("ALFR") && f.size() >= 4) {
						if (const uint32_t ref = rd<uint32_t>(f, 0))
							qustBuf.push_back(ref);
					} else if (ft == sig("VMAD") && !f.empty()) {
						extractQustVmadObjectRefs(f, qustBuf);
					}
				});
				for (uint32_t rawRef : qustBuf) {
					const uint64_t refKey = resolveKey(rawRef);
					if (const auto g = lookupGroup(forms->refs, refKey))
						out.qustRefs.emplace_back(*g, refKey);
				}
			} else if (r.type == sig("WRLD")) {
				const uint64_t worldKey = resolveKey(r.formId);
				if (!worldKey)
					return;
				std::string edid;
				uint64_t parentKey = 0;
				uint16_t parentFlags = 0;
				bool hasDnam = false;
				float defLand = 0, defWater = 0;
				std::vector<uint64_t> largeRefs;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						edid = lower(zstr(f));
					else if (t == sig("WNAM") && f.size() >= 4)
						parentKey = resolveKey(rd<uint32_t>(f, 0));
					else if (t == sig("PNAM") && f.size() >= 2)
						parentFlags = rd<uint16_t>(f, 0);
					else if (t == sig("DNAM") && f.size() >= 8) {
						hasDnam = true;
						defLand = rd<float>(f, 0);
						defWater = rd<float>(f, 4);
					} else if (t == sig("RNAM") && f.size() >= 8) {
						const uint32_t n = rd<uint32_t>(f, 4);
						for (size_t k = 0; k < n && 8 + k * 8 + 8 <= f.size(); ++k)
							if (const uint64_t rk = resolveKey(rd<uint32_t>(f, 8 + k * 8)))
								largeRefs.push_back(rk);
					}
				});

				uint32_t group = kNewWorldFormGroup;
				if (const auto g = lookupGroup(forms->worlds, worldKey))
					group = *g;
				else if (parentKey && (parentFlags & world::kParentUseLod))
					if (const auto pg = lookupGroup(forms->worlds, parentKey))
						group = *pg;

				worldGroupByLocal[r.formId] = group;
				worldKeyByLocal[r.formId] = worldKey;

				// WRLD header (identical ITM copies produce the exact same hash).
				const uint64_t hdrRecKey = Fnv{worldKey}.add(sig("WRLD")).h;
				const uint64_t hdrVal = Fnv{}.str(edid).add(parentKey).add(parentFlags).h;
				out.records.push_back({hdrRecKey, hdrVal, group, 0});
				if (hasDnam) {
					const uint64_t dnamRecKey = Fnv{worldKey}.add(sig("DNAM")).h;
					const uint64_t dnamVal = Fnv{}.add(hashFloat(defLand)).add(hashFloat(defWater)).h;
					out.records.push_back({dnamRecKey, dnamVal, group, 0});
				}
				for (uint64_t rk : largeRefs)
					out.rnamHashes.emplace_back(group, Fnv{worldKey}.add(rk).add(static_cast<uint8_t>(out.isMaster)).h);
			} else if (ctx.world && r.type == sig("CELL")) {
				if (r.flags & RecFlag::Deleted)
					return;
				const auto git = worldGroupByLocal.find(ctx.world);
				const auto wit = worldKeyByLocal.find(ctx.world);
				if (git == worldGroupByLocal.end() || wit == worldKeyByLocal.end())
					return;
				const uint32_t group = git->second;
				const uint64_t worldKey = wit->second;
				bool hasGrid = false;
				int32_t cx = 0, cy = 0;
				uint64_t locKey = 0;
				uint8_t flags = 0;
				float water = kWaterDefault;
				bool hasXclr = false;
				std::vector<uint64_t> matchedRegs;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("XCLC") && f.size() >= 8) {
						cx = rd<int32_t>(f, 0);
						cy = rd<int32_t>(f, 4);
						hasGrid = true;
					} else if (t == sig("XLCN") && f.size() >= 4) {
						locKey = resolveKey(rd<uint32_t>(f, 0));
					} else if (t == sig("XCLR") && f.size() >= 4 && !forms->bosRegions.empty()) {
						hasXclr = true;
						for (size_t o = 0; o + 4 <= f.size(); o += 4) {
							const uint64_t rk = resolveKey(rd<uint32_t>(f, o));
							if (rk && std::ranges::binary_search(forms->bosRegions, rk))
								matchedRegs.push_back(rk);
						}
					} else if (t == sig("DATA") && !f.empty()) {
						flags = f[0];
					} else if (t == sig("XCLW") && f.size() >= 4) {
						water = rd<float>(f, 0);
					}
				});
				if (!hasGrid)
					return;
				cellGrid[r.formId] = {cx, cy};
				if (locKey)
					out.records.push_back({Fnv{worldKey}.add(sig("XLCN")).add(cx).add(cy).h, locKey, group, 0});
				if (hasXclr) {
					std::ranges::sort(matchedRegs);
					matchedRegs.erase(std::ranges::unique(matchedRegs).begin(), matchedRegs.end());
					Fnv rh;
					rh.add(matchedRegs.size());
					for (uint64_t rk : matchedRegs)
						rh.add(rk);
					out.records.push_back({Fnv{worldKey}.add(sig("XCLR")).add(cx).add(cy).h, rh.h, group, 0});
				}
				const bool hasWater = (flags & kCellHasWater) != 0;
				out.records.push_back({Fnv{worldKey}.add(sig("XCLW")).add(cx).add(cy).h,
					Fnv{}.add(hasWater).add(hasWater ? hashFloat(water) : uint64_t{0}).h, group, 0});
			} else if (ctx.world && r.type == sig("LAND")) {
				const auto git = worldGroupByLocal.find(ctx.world);
				const auto wit = worldKeyByLocal.find(ctx.world);
				const auto cit = cellGrid.find(ctx.cell);
				if (git == worldGroupByLocal.end() || wit == worldKeyByLocal.end() || cit == cellGrid.end())
					return;
				bool hasVhgt = false;
				Fnv lh;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("VHGT") && f.size() >= world::kHeightsFieldSize) {
						hasVhgt = true;
						lh.add(t).bytes(f.data(), world::kHeightsFieldSize);
					} else if (t == sig("BTXT") && f.size() >= 8 && f[4] <= 3) {
						lh.add(t).add(resolveKey(rd<uint32_t>(f, 0))).add(f[4]);
					} else if (t == sig("ATXT") && f.size() >= 8 && f[4] <= 3) {
						lh.add(t).add(resolveKey(rd<uint32_t>(f, 0))).add(f[4]).add(rd<uint16_t>(f, 6));
					} else if (t == sig("VTXT") && !f.empty()) {
						lh.add(t).add(f.size()).bytes(f.data(), f.size());
					} else if (t == sig("VCLR") && f.size() >= 33 * 33 * 3) {
						lh.add(t).bytes(f.data(), 33 * 33 * 3);
					}
				});
				if (!hasVhgt)
					return;
				const uint64_t landKey = Fnv{wit->second}.add(sig("LAND")).add(cit->second[0]).add(cit->second[1]).h;
				out.records.push_back({landKey, lh.h, git->second, 0});
			} else if (ctx.world && r.type == sig("REFR")) {
				const auto git = worldGroupByLocal.find(ctx.world);
				if (git == worldGroupByLocal.end())
					return;
				const uint64_t refKey = resolveKey(r.formId);
				if (!refKey)
					return;
				const uint32_t relevantFlags = r.flags & (RecFlag::Deleted | RecFlag::InitiallyDisabled | RecFlag::Persistent | RecFlag::IsFullLod);
				uint64_t baseKey = 0;
				std::array<float, 6> data{};
				float scale = 1.0f;
				uint64_t enableParent = 0;
				uint8_t enableFlags = 0;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("NAME") && f.size() >= 4)
						baseKey = resolveKey(rd<uint32_t>(f, 0));
					else if (t == sig("DATA") && f.size() >= 24)
						std::memcpy(data.data(), f.data(), 24);
					else if (t == sig("XSCL") && f.size() >= 4)
						scale = rd<float>(f, 0);
					else if (t == sig("XESP") && f.size() >= 5) {
						enableParent = resolveKey(rd<uint32_t>(f, 0));
						enableFlags = f[4];
					}
				});
				Fnv rh;
				rh.add(relevantFlags).add(out.isMaster).add(baseKey);
				for (float v : data)
					rh.add(hashFloat(v));
				rh.add(hashFloat(scale)).add(enableParent).add(enableFlags);
				if (ctx.groupType == GroupType::CellTemporary && !(r.flags & RecFlag::Persistent) && ctx.cell) {
					if (const auto cit = cellGrid.find(ctx.cell); cit != cellGrid.end())
						rh.add(uint8_t{1}).add(cit->second[0]).add(cit->second[1]);
				}
				if ((r.formId >> 24) < masterCount) {
					out.records.push_back({refKey, rh.h, git->second, 0});
				} else {
					ownByGroup[git->second].add(refKey).add(rh.h);
				}
			}
		});

		for (auto& [g, fh] : ownByGroup)
			out.ownHashes.emplace_back(g, fh.h | 1);
		std::ranges::sort(out.ownHashes);
		std::ranges::sort(out.rnamHashes);
		out.rnamHashes.erase(std::ranges::unique(out.rnamHashes).begin(), out.rnamHashes.end());
		std::ranges::sort(out.qustRefs);
		out.qustRefs.erase(std::ranges::unique(out.qustRefs).begin(), out.qustRefs.end());
		return out;
	}

	struct CachedPluginFile {
		uint64_t formsHash = 0;
		std::vector<PluginCacheEntry> entries;
	};

	std::optional<CachedPluginFile> loadPluginCache(const fs::path& out)
	{
		if (out.empty())
			return std::nullopt;
		const auto bytes = readBytes(pluginCachePath(out));
		if (!bytes || bytes->size() < 8)
			return std::nullopt;
		BinReader r{*bytes};
		const auto magic = r.get<std::array<char, 8>>();
		if (!r.ok || magic != kCacheMagic)
			return std::nullopt;
		CachedPluginFile cf;
		cf.formsHash = r.get<uint64_t>();
		const uint32_t count = r.get<uint32_t>();
		if (!r.ok)
			return std::nullopt;
		cf.entries.reserve(count);
		for (uint32_t i = 0; i < count && r.ok; ++i) {
			PluginCacheEntry e;
			e.plugin = r.str();
			e.stamp = r.get<uint64_t>();
			e.isMaster = r.get<uint8_t>() != 0;
			e.isLight = r.get<uint8_t>() != 0;
			e.mastersStateHash = r.get<uint64_t>();
			e.masterHashes = r.vec<uint64_t>();
			e.ownHashes = r.vec<std::pair<uint32_t, uint64_t>>();
			e.records = r.vec<PluginRecordEntry>();
			e.rnamHashes = r.vec<std::pair<uint32_t, uint64_t>>();
			e.qustRefs = r.vec<std::pair<uint32_t, uint64_t>>();
			if (r.ok && !e.plugin.empty())
				cf.entries.push_back(std::move(e));
		}
		if (!r.ok || r.at != bytes->size())
			return std::nullopt;
		return cf;
	}

	uint64_t pluginGroupDigest(const PluginCacheEntry& e, uint32_t g)
	{
		Fnv h;
		bool any = false;
		for (const auto& [og, oh] : e.ownHashes)
			if (og == g) {
				h.add(uint8_t{1}).add(oh);
				any = true;
			}
		// Sort record digests for this group so internal order does not affect per-plugin diff.
		std::vector<std::pair<uint64_t, uint64_t>> recs;
		for (const auto& rec : e.records)
			if (rec.group == g)
				recs.emplace_back(rec.key, Fnv{rec.hash}.add(rec.mode).h);
		if (!recs.empty()) {
			std::ranges::sort(recs);
			for (const auto& [k, v] : recs)
				h.add(uint8_t{2}).add(k).add(v);
			any = true;
		}
		for (const auto& [rg, rh] : e.rnamHashes)
			if (rg == g) {
				h.add(uint8_t{3}).add(rh);
				any = true;
			}
		for (const auto& [qg, qk] : e.qustRefs)
			if (qg == g) {
				h.add(uint8_t{4}).add(qk);
				any = true;
			}
		return any ? (h.h | 1) : 0;
	}

	struct GroupEval {
		uint64_t hash = 0;
		// key -> (winnerHash, lastHash, winnerPlugin)
		std::unordered_map<uint64_t, std::tuple<uint64_t, uint64_t, std::string>> winners;
	};

	std::unordered_map<uint32_t, GroupEval> evaluateGroups(const std::vector<PluginCacheEntry>& entries)
	{
		std::unordered_map<uint32_t, GroupEval> groups;
		std::unordered_map<uint32_t, std::vector<std::pair<std::string, uint64_t>>> own;
		std::unordered_map<uint32_t, std::vector<uint64_t>> rnams;
		std::unordered_map<uint32_t, std::vector<uint64_t>> qusts;

		for (const auto& e : entries) {
			const std::string low = lower(e.plugin);
			for (const auto& [g, oh] : e.ownHashes)
				own[g].emplace_back(low, oh);
			for (const auto& rec : e.records) {
				auto& w = groups[rec.group].winners;
				if (rec.mode == 0) {
					w[rec.key] = {rec.hash, rec.hash, e.plugin};
				} else {
					auto [it, inserted] = w.emplace(rec.key, std::tuple<uint64_t, uint64_t, std::string>{rec.hash, rec.hash, e.plugin});
					if (!inserted && std::get<1>(it->second) != rec.hash) {
						std::get<0>(it->second) = Fnv{std::get<0>(it->second)}.add(rec.hash).h;
						std::get<1>(it->second) = rec.hash;
						std::get<2>(it->second) = e.plugin;
					}
				}
			}
			for (const auto& [g, rh] : e.rnamHashes)
				rnams[g].push_back(rh);
			for (const auto& [g, qk] : e.qustRefs)
				qusts[g].push_back(qk);
		}

		std::set<uint32_t> allGroups;
		for (const auto& [g, _] : groups) allGroups.insert(g);
		for (const auto& [g, _] : own) allGroups.insert(g);
		for (const auto& [g, _] : rnams) allGroups.insert(g);
		for (const auto& [g, _] : qusts) allGroups.insert(g);

		for (uint32_t g : allGroups) {
			Fnv h;
			h.add(kPluginKeyVersion);
			if (auto it = own.find(g); it != own.end()) {
				std::ranges::sort(it->second);
				h.add(uint8_t{1}).add(it->second.size());
				for (const auto& [nm, oh] : it->second)
					h.str(nm).add(oh);
			}
			auto& ev = groups[g];
			if (!ev.winners.empty()) {
				std::vector<std::pair<uint64_t, uint64_t>> sorted;
				sorted.reserve(ev.winners.size());
				for (const auto& [k, tup] : ev.winners)
					sorted.emplace_back(k, std::get<0>(tup));
				std::ranges::sort(sorted, {}, &std::pair<uint64_t, uint64_t>::first);
				h.add(uint8_t{2}).add(sorted.size());
				for (const auto& [k, v] : sorted)
					h.add(k).add(v);
			}
			if (auto it = rnams.find(g); it != rnams.end()) {
				std::ranges::sort(it->second);
				it->second.erase(std::ranges::unique(it->second).begin(), it->second.end());
				h.add(uint8_t{3}).add(it->second.size());
				for (uint64_t rh : it->second)
					h.add(rh);
			}
			if (auto it = qusts.find(g); it != qusts.end()) {
				std::ranges::sort(it->second);
				it->second.erase(std::ranges::unique(it->second).begin(), it->second.end());
				h.add(uint8_t{4}).add(it->second.size());
				for (uint64_t qk : it->second)
					h.add(qk);
			}
			ev.hash = h.h;
		}
		return groups;
	}

	uint64_t hashGroupMap(const std::unordered_map<uint32_t, GroupEval>& groups, uint32_t g)
	{
		const auto it = groups.find(g);
		return it != groups.end() ? it->second.hash : 0;
	}

	std::vector<std::string> diffGroup(uint32_t g, const std::vector<PluginCacheEntry>& prev, const std::vector<PluginCacheEntry>& curr,
		const std::unordered_map<uint32_t, GroupEval>& prevEval, const std::unordered_map<uint32_t, GroupEval>& currEval)
	{
		std::vector<std::string> out;
		std::unordered_map<std::string, uint64_t> prevDig, currDig;
		for (const auto& e : prev)
			if (const uint64_t d = pluginGroupDigest(e, g))
				prevDig.emplace(lower(e.plugin), d);
		for (const auto& e : curr)
			if (const uint64_t d = pluginGroupDigest(e, g)) {
				const std::string lo = lower(e.plugin);
				currDig.emplace(lo, d);
				const auto it = prevDig.find(lo);
				if (it == prevDig.end())
					out.push_back(e.plugin + " (added)");
				else if (it->second != d)
					out.push_back(e.plugin + " (modified)");
			}
		for (const auto& e : prev)
			if (const uint64_t d = pluginGroupDigest(e, g); d && !currDig.contains(lower(e.plugin)))
				out.push_back(e.plugin + " (removed)");
		if (out.empty() && hashGroupMap(prevEval, g) != hashGroupMap(currEval, g)) {
			const auto pit = prevEval.find(g);
			const auto cit = currEval.find(g);
			if (pit != prevEval.end() && cit != currEval.end()) {
				for (const auto& [k, ctup] : cit->second.winners) {
					const auto it = pit->second.winners.find(k);
					if (it != pit->second.winners.end() && std::get<0>(it->second) != std::get<0>(ctup)) {
						out.push_back(std::get<2>(ctup) + " (conflict order)");
						break;
					}
				}
			}
		}
		return out;
	}
}

LodForms buildLodForms(const world::WorldModel& model, const BosStats* bos, const LodFormExtras* extras)
{
	LodForms f;
	std::unordered_map<std::string, uint32_t> groupIdxByName;
	auto groupForName = [&](const std::string& edid) -> uint32_t {
		const std::string lo = lower(edid);
		auto [it, inserted] = groupIdxByName.emplace(lo, static_cast<uint32_t>(f.groups.size()));
		if (inserted)
			f.groups.push_back(lo);
		return it->second;
	};

	// Resolve effective LOD parent world for each worldspace (matching mergedChildren).
	std::unordered_map<uint32_t, uint32_t> worldToGroup;
	std::unordered_map<uint64_t, uint32_t> worldsMap;
	for (const auto& [wid, w] : model.worlds) {
		uint32_t rootId = wid;
		for (int depth = 0; depth < 8; ++depth) {
			const auto it = model.worlds.find(rootId);
			if (it == model.worlds.end() || !it->second.parent || !(it->second.parentFlags & world::kParentUseLod))
				break;
			if (!model.worlds.contains(it->second.parent))
				break;
			rootId = it->second.parent;
		}
		const auto& rootWorld = model.worlds.at(rootId);
		const uint32_t g = groupForName(rootWorld.editorId.empty() ? std::format("{:08x}", rootId) : rootWorld.editorId);
		worldToGroup[wid] = g;
		if (const uint64_t wk = model.formKeys.of(wid))
			worldsMap[wk] = g;
	}

	std::unordered_map<uint64_t, uint32_t> refsMap, basesMap, txstsMap, matosMap, ltexsMap, lctnsMap;
	std::unordered_map<uint32_t, uint32_t> usedBaseIds;
	for (const auto& [wid, w] : model.worlds) {
		const uint32_t g = worldToGroup.at(wid);
		for (const auto& [rid, r] : w.refs) {
			if (const uint64_t rk = model.formKeys.of(rid))
				refsMap[rk] = g;
			if (r.base) {
				auto [it, inserted] = usedBaseIds.emplace(r.base, g);
				if (!inserted && it->second != g)
					it->second = kGlobalFormGroup;
			}
		}
		for (const auto& [_, locId] : w.cellLocations) {
			uint32_t cur = locId;
			for (int depth = 0; depth < 16 && cur; ++depth) {
				assignGroup(lctnsMap, model.formKeys.of(cur), g);
				const auto it = model.locations.find(cur);
				if (it == model.locations.end())
					break;
				cur = it->second.parent;
			}
		}
	}

	if (extras) {  // a swap's target counts where its original is placed
		const auto placed = usedBaseIds;
		for (const auto& [from, to] : extras->baseSwaps)
			if (const auto it = placed.find(from); it != placed.end())
				if (auto [t, inserted] = usedBaseIds.emplace(to, it->second); !inserted && t->second != it->second)
					t->second = kGlobalFormGroup;
	}

	for (const auto& [bid, g] : usedBaseIds) {
		assignGroup(basesMap, model.formKeys.of(bid), g);
		if (const auto it = model.bases.find(bid); it != model.bases.end()) {
			const auto& b = it->second;
			if (b.material)
				assignGroup(matosMap, model.formKeys.of(b.material), g);
			for (const auto& alt : b.alternates)
				if (alt.textureSet)
					assignGroup(txstsMap, model.formKeys.of(alt.textureSet), g);
		}
	}
	for (const auto& [ltexId, txstId] : model.landTextures) {
		assignGroup(ltexsMap, model.formKeys.of(ltexId), kGlobalFormGroup);
		if (txstId)
			assignGroup(txstsMap, model.formKeys.of(txstId), kGlobalFormGroup);
	}
	if (bos) {
		for (uint64_t bk : bos->extraBaseKeys)
			if (bk)
				basesMap.emplace(bk, kGlobalFormGroup);
		f.bosEdids = bos->extraBaseEdids;
		f.bosRegions = bos->extraRegionKeys;
	}
	if (extras) {
		for (uint64_t k : extras->baseKeys)
			basesMap.emplace(k, kGlobalFormGroup);
		for (uint64_t k : extras->landKeys)
			ltexsMap.emplace(k, kGlobalFormGroup);
		f.bosEdids.insert(f.bosEdids.end(), extras->baseEdids.begin(), extras->baseEdids.end());
		std::ranges::sort(f.bosEdids);
		f.bosEdids.erase(std::ranges::unique(f.bosEdids).begin(), f.bosEdids.end());
	}

	f.worlds = sortedPairs(worldsMap);
	f.refs = sortedPairs(refsMap);
	f.bases = sortedPairs(basesMap);
	f.txsts = sortedPairs(txstsMap);
	f.matos = sortedPairs(matosMap);
	f.ltexs = sortedPairs(ltexsMap);
	f.lctns = sortedPairs(lctnsMap);

	Fnv h;
	h.add(kPluginKeyVersion).add(f.groups.size());
	for (const auto& g : f.groups)
		h.str(g);
	for (const auto* vec : {&f.worlds, &f.refs, &f.bases, &f.txsts, &f.matos, &f.ltexs, &f.lctns}) {
		h.add(vec->size());
		for (const auto& [k, g] : *vec)
			h.add(k).add(g);
	}
	h.add(f.bosEdids.size());
	for (uint64_t eh : f.bosEdids)
		h.add(eh);
	h.add(f.bosRegions.size());
	for (uint64_t rk : f.bosRegions)
		h.add(rk);
	f.hash = h.h | 1;
	return f;
}

void saveLodForms(const fs::path& out, const LodForms& f)
{
	if (out.empty())
		return;
	BinWriter w;
	w.put(kFormsMagic);
	w.put(f.hash);
	w.put(static_cast<uint32_t>(f.groups.size()));
	for (const auto& g : f.groups)
		w.str(g);
	w.vec(f.worlds);
	w.vec(f.refs);
	w.vec(f.bases);
	w.vec(f.txsts);
	w.vec(f.matos);
	w.vec(f.ltexs);
	w.vec(f.lctns);
	w.vec(f.bosEdids);
	w.vec(f.bosRegions);
	replaceFile(lodFormsPath(out), w.b);
}

std::optional<LodForms> loadLodForms(const fs::path& out)
{
	if (out.empty())
		return std::nullopt;
	const auto bytes = readBytes(lodFormsPath(out));
	if (!bytes || bytes->size() < 8)
		return std::nullopt;
	BinReader r{*bytes};
	if (r.get<std::array<char, 8>>() != kFormsMagic || !r.ok)
		return std::nullopt;
	LodForms f;
	f.hash = r.get<uint64_t>();
	const uint32_t gcount = r.get<uint32_t>();
	if (!r.ok)
		return std::nullopt;
	f.groups.reserve(gcount);
	for (uint32_t i = 0; i < gcount && r.ok; ++i)
		f.groups.push_back(r.str());
	f.worlds = r.vec<std::pair<uint64_t, uint32_t>>();
	f.refs = r.vec<std::pair<uint64_t, uint32_t>>();
	f.bases = r.vec<std::pair<uint64_t, uint32_t>>();
	f.txsts = r.vec<std::pair<uint64_t, uint32_t>>();
	f.matos = r.vec<std::pair<uint64_t, uint32_t>>();
	f.ltexs = r.vec<std::pair<uint64_t, uint32_t>>();
	f.lctns = r.vec<std::pair<uint64_t, uint32_t>>();
	f.bosEdids = r.vec<uint64_t>();
	f.bosRegions = r.vec<uint64_t>();
	if (!r.ok || r.at != bytes->size() || !f.hash)
		return std::nullopt;
	return f;
}

uint64_t PluginKeyResult::keyForWorld(std::string_view worldEditorId) const
{
	if (const auto it = worldKeys.find(lower(worldEditorId)); it != worldKeys.end())
		return it->second;
	return Fnv{globalKey}.add(uint64_t{0}).h;
}

const std::vector<std::string>& PluginKeyResult::changedForWorld(std::string_view worldEditorId) const
{
	if (const auto it = changedByWorld.find(lower(worldEditorId)); it != changedByWorld.end() && !it->second.empty())
		return it->second;
	return changedPlugins;
}

PluginKeyResult pluginLodKeyWithCache(const vfs::AssetSource& assets,
	const std::vector<std::pair<std::string, fs::path>>& files,
	const fs::path& out)
{
	PluginKeyResult res;
	const auto forms = loadLodForms(out);
	const auto prevCache = loadPluginCache(out);
	res.formsHash = forms ? forms->hash : 0;

	std::unordered_map<std::string, size_t> prevByName;
	if (prevCache) {
		prevByName.reserve(prevCache->entries.size());
		for (size_t i = 0; i < prevCache->entries.size(); ++i)
			prevByName.emplace(lower(prevCache->entries[i].plugin), i);
	}

	struct Active {
		std::string name;
		fs::path path;
		uint64_t stamp = 0;
		size_t prevIdx = SIZE_MAX;
		bool isLight = false;
	};
	std::vector<Active> active;
	active.reserve(files.size());
	std::unordered_set<std::string> seen;
	for (const auto& [name, path] : files) {
		if (world::isGeneratedLodPlugin(name))
			continue;
		const std::string lo = lower(name);
		if (!seen.insert(lo).second)
			continue;
		const uint64_t st = assets.stamp(name);
		size_t prevIdx = SIZE_MAX;
		bool isLight = false;
		if (const auto it = prevByName.find(lo); it != prevByName.end() && prevCache->entries[it->second].stamp == st) {
			prevIdx = it->second;
			isLight = prevCache->entries[prevIdx].isLight;
		}
		active.push_back({name, path, st, prevIdx, isLight});
	}

	// Read TES4 headers (light flag) only for plugins whose stamp is not in cache.
	std::vector<size_t> needHdr;
	for (size_t i = 0; i < active.size(); ++i)
		if (active[i].prevIdx == SIZE_MAX)
			needHdr.push_back(i);
	if (!needHdr.empty()) {
		parallelFor(needHdr.size(), 0, [&](size_t k) {
			auto& a = active[needHdr[k]];
			if (auto p = esp::Plugin::open(a.path, a.name, true))
				a.isLight = p->isLight();
		});
	}

	std::unordered_map<uint64_t, uint8_t> activeLightByHash;
	activeLightByHash.reserve(active.size());
	for (const auto& a : active)
		activeLightByHash.emplace(Fnv{}.str(lower(a.name)).h, a.isLight ? uint8_t{2} : uint8_t{1});

	const bool cacheCompatible = prevCache && prevCache->formsHash == res.formsHash;

	res.cache.resize(active.size());
	std::vector<size_t> toScan;
	for (size_t i = 0; i < active.size(); ++i) {
		if (cacheCompatible && active[i].prevIdx != SIZE_MAX) {
			const auto& prev = prevCache->entries[active[i].prevIdx];
			if (computeMastersStateHash(prev.masterHashes, activeLightByHash) == prev.mastersStateHash) {
				res.cache[i] = prev;
				continue;
			}
		}
		toScan.push_back(i);
	}
	if (!toScan.empty()) {
		res.cacheStale = true;
		parallelFor(toScan.size(), 0, [&](size_t k) {
			const auto& a = active[toScan[k]];
			res.cache[toScan[k]] = scanPlugin(a.name, a.path, a.stamp, forms ? &*forms : nullptr, activeLightByHash);
		});
	}
	if (!prevCache && !out.empty())
		res.cacheStale = true;
	else if (prevCache && (prevCache->formsHash != res.formsHash || prevCache->entries.size() != res.cache.size()))
		res.cacheStale = true;
	else if (prevCache) {
		for (size_t i = 0; i < res.cache.size(); ++i)
			if (!iequals(prevCache->entries[i].plugin, res.cache[i].plugin)) {
				res.cacheStale = true;
				break;
			}
	}

	const auto currEval = evaluateGroups(res.cache);
	res.globalKey = hashGroupMap(currEval, kGlobalFormGroup);
	const uint64_t newWorldHash = hashGroupMap(currEval, kNewWorldFormGroup);

	Fnv combined;
	combined.add(kPluginKeyVersion).add(res.globalKey).add(newWorldHash);
	if (forms) {
		std::vector<std::pair<std::string, uint32_t>> sortedGroups;
		sortedGroups.reserve(forms->groups.size());
		for (uint32_t gi = 0; gi < static_cast<uint32_t>(forms->groups.size()); ++gi)
			sortedGroups.emplace_back(forms->groups[gi], gi);
		std::ranges::sort(sortedGroups);
		for (const auto& [name, gi] : sortedGroups) {
			const uint64_t gh = hashGroupMap(currEval, gi);
			res.worldKeys.emplace(name, Fnv{res.globalKey}.add(gh).h);
			combined.str(name).add(gh);
		}
	}
	res.key = combined.h;

	if (cacheCompatible && res.cacheStale) {
		const auto prevEval = evaluateGroups(prevCache->entries);
		auto globalDiff = diffGroup(kGlobalFormGroup, prevCache->entries, res.cache, prevEval, currEval);
		std::set<std::string> globalSeen(globalDiff.begin(), globalDiff.end());
		res.changedPlugins = globalDiff;
		if (forms) {
			for (uint32_t gi = 0; gi < static_cast<uint32_t>(forms->groups.size()); ++gi) {
				auto wd = diffGroup(gi, prevCache->entries, res.cache, prevEval, currEval);
				std::vector<std::string> merged = globalDiff;
				for (const auto& s : wd) {
					if (!globalSeen.contains(s))
						merged.push_back(s);
					if (std::ranges::find(res.changedPlugins, s) == res.changedPlugins.end())
						res.changedPlugins.push_back(s);
				}
				if (!merged.empty())
					res.changedByWorld.emplace(forms->groups[gi], std::move(merged));
			}
		}
		auto nwd = diffGroup(kNewWorldFormGroup, prevCache->entries, res.cache, prevEval, currEval);
		for (const auto& s : nwd)
			if (std::ranges::find(res.changedPlugins, s) == res.changedPlugins.end())
				res.changedPlugins.push_back(s);
	}
	return res;
}

void savePluginHashes(const fs::path& out, const PluginKeyResult& result)
{
	if (out.empty())
		return;
	BinWriter w;
	w.put(kCacheMagic);
	w.put(result.formsHash);
	w.put(static_cast<uint32_t>(result.cache.size()));
	for (const auto& e : result.cache) {
		w.str(e.plugin);
		w.put(e.stamp);
		w.put(static_cast<uint8_t>(e.isMaster));
		w.put(static_cast<uint8_t>(e.isLight));
		w.put(e.mastersStateHash);
		w.vec(e.masterHashes);
		w.vec(e.ownHashes);
		w.vec(e.records);
		w.vec(e.rnamHashes);
		w.vec(e.qustRefs);
	}
	replaceFile(pluginCachePath(out), w.b);
	// Clean up legacy v1 text cache if present.
	std::error_code ec;
	fs::remove(pathBelow(out, "lodlite\\plugins.hashes"), ec);
}

}
