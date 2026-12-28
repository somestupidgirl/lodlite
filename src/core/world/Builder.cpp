#include "world/Builder.h"
#include "util/Time.h"
#include "util/Parallel.h"
#include "util/Text.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <optional>

namespace lodlite::world {

using namespace esp;

bool Placement::alwaysPresent() const
{
	return !(flags & RecFlag::Deleted) && !startsDisabled && !switchable;
}

bool Placement::isFullLod() const
{
	constexpr uint32_t kNeverfade = RecFlag::Persistent | RecFlag::IsFullLod;
	return (flags & kNeverfade) == kNeverfade;
}

std::array<int, 2> Placement::cell() const
{
	return {static_cast<int>(std::floor(pos[0] / 4096.0f)), static_cast<int>(std::floor(pos[1] / 4096.0f))};
}

auto WorldModel::children(uint32_t parentId) const -> std::vector<std::pair<uint32_t, const Worldspace*>>
{
	std::vector<std::pair<uint32_t, const Worldspace*>> out;
	for (auto& [id, w] : worlds)
		if (w.parent == parentId)
			out.emplace_back(id, &w);
	std::ranges::sort(out, {}, &std::pair<uint32_t, const Worldspace*>::first);
	return out;
}

const Worldspace* WorldModel::findWorld(std::string_view editorId, uint32_t* idOut) const
{
	for (auto& [id, w] : worlds) {
		if (iequals(w.editorId, editorId)) {
			if (idOut)
				*idOut = id;
			return &w;
		}
	}
	return nullptr;
}

TextureSet readTextureSet(std::span<const uint8_t> recordData)
{
	TextureSet ts;
	forEachField(recordData, [&](Sig t, std::span<const uint8_t> f) {
		if (t == sig("EDID"))
			ts.editorId = zstr(f);
		else if (t >= sig("TX00") && t <= sig("TX07") && (t & 0xFFFFFF) == (sig("TX00") & 0xFFFFFF))  // TX0n: n is the top byte
			ts.textures[(t >> 24) - '0'] = zstr(f);
	});
	return ts;
}

namespace {

	std::optional<BaseKind> kindOf(Sig s)
	{
		switch (s) {
		case sig("STAT"): return BaseKind::Static;
		case sig("MSTT"): return BaseKind::MovableStatic;
		case sig("TREE"): return BaseKind::Tree;
		case sig("ACTI"): return BaseKind::Activator;
		case sig("FURN"): return BaseKind::Furniture;
		case sig("DOOR"): return BaseKind::Door;
		case sig("CONT"): return BaseKind::Container;
		case sig("FLOR"): return BaseKind::Flora;
		case sig("LIGH"): return BaseKind::Light;
		default: return std::nullopt;
		}
	}

	// MODS: count, then {name length, name, TXST, 3D index}. Stops at a truncated entry.
	template <class Globalize>
	std::vector<AlternateTexture> readAlternates(std::span<const uint8_t> f, Globalize&& global)
	{
		std::vector<AlternateTexture> out;
		if (f.size() < 4)
			return out;
		const uint32_t n = rd<uint32_t>(f, 0);
		for (size_t o = 4, k = 0; k < n && o + 4 <= f.size(); ++k) {
			const size_t len = rd<uint32_t>(f, o), name = o + 4, tail = name + len;
			if (tail + 8 > f.size())
				break;
			const uint32_t txst = rd<uint32_t>(f, tail);
			out.push_back({std::string(zstr(f.subspan(name, len))), rd<int32_t>(f, tail + 4), txst ? global(txst) : 0});
			o = tail + 8;
		}
		return out;
	}

	// What one plugin contributes, already in runtime FormIDs. Built in parallel.
	struct PluginData {
		struct World {
			uint32_t id;
			uint32_t flags;
			std::string editorId;
			uint32_t parent = 0;
			uint16_t parentFlags = 0;
			std::vector<uint32_t> largeRefs;
		};
		struct Ref {
			uint32_t world, id;
			Placement p;
		};
		struct CellLoc {
			uint32_t world;
			int32_t x, y;
			uint32_t location;
		};
		struct CellRegs {
			uint32_t world;
			int32_t x, y;
			std::vector<uint32_t> regions;
		};
		struct CellNavm {
			uint32_t world, id;
			int32_t x, y;
			bool deleted = false;
		};
		std::vector<std::pair<uint32_t, BaseObject>> bases;
		std::vector<std::pair<uint32_t, MaterialObject>> materials;
		std::vector<std::pair<uint32_t, TextureSet>> textureSets;
		std::vector<std::pair<uint32_t, uint32_t>> landTextures;
		std::vector<std::pair<uint32_t, Location>> locations;
		std::vector<std::pair<uint32_t, std::string>> regions;
		std::vector<World> worlds;
		std::vector<CellLoc> cellLocs;
		std::vector<CellRegs> cellRegs;
		std::vector<CellNavm> cellNavms;
		std::vector<Ref> refs;
		std::vector<uint32_t> landWorlds;
		std::vector<uint32_t> questRefs;  // REFRs targeted by QUST ALFR aliases or VMAD script properties
		size_t unresolved = 0;
	};

	// Extracts globalized FormIDs of Object / ObjectArray properties from a QUST VMAD subrecord.
	// Bounds-checked: stops cleanly on truncated or unfamiliar property layouts.
	template <class Globalize>
	void extractVmadObjectRefs(std::span<const uint8_t> f, std::vector<uint32_t>& out, Globalize&& global)
	{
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
				o += 4;  // unused (u16) + alias (i16)
				formId = readU32();
			} else {
				formId = readU32();
				o += 4;  // alias (i16) + unused (u16)
			}
			if (formId)
				if (const uint32_t g = global(formId))
					out.push_back(g);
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
				++o;  // status
			}
			if (!need(2))
				return;
			const uint16_t propCount = readU16();
			for (uint16_t p = 0; p < propCount; ++p) {
				if (!skipWStr() || !need(2))
					return;
				const uint8_t type = readU8();
				++o;  // status
				switch (type) {
				case 1:  // Object
					if (!readObjForm(objFormat)) return;
					break;
				case 2:  // String
					if (!skipWStr()) return;
					break;
				case 3:  // Int
				case 4:  // Float
					if (!need(4)) return;
					o += 4;
					break;
				case 5:  // Bool
					if (!need(1)) return;
					o += 1;
					break;
				case 11: {  // Object array
					if (!need(4)) return;
					const uint32_t n = readU32();
					for (uint32_t i = 0; i < n; ++i)
						if (!readObjForm(objFormat)) return;
					break;
				}
				case 12: {  // String array
					if (!need(4)) return;
					const uint32_t n = readU32();
					for (uint32_t i = 0; i < n; ++i)
						if (!skipWStr()) return;
					break;
				}
				case 13:  // Int array
				case 14: {  // Float array
					if (!need(4)) return;
					const uint32_t n = readU32();
					if (!need(size_t(n) * 4)) return;
					o += size_t(n) * 4;
					break;
				}
				case 15: {  // Bool array
					if (!need(4)) return;
					const uint32_t n = readU32();
					if (!need(n)) return;
					o += n;
					break;
				}
				default:
					return;  // unknown property type: stop safely
				}
			}
		}
	}

	PluginData extract(const LoadOrder& lo, size_t idx)
	{
		PluginData out;
		const auto& plugin = lo.entry(idx).plugin;
		const uint16_t pluginIdx = static_cast<uint16_t>(idx);
		auto global = [&](uint32_t local) {
			uint32_t g = lo.globalize(idx, local);
			if (!g)
				++out.unresolved;
			return g;
		};
		auto topFilter = [](Sig label) { return label == sig("WRLD") || label == sig("MATO") || label == sig("TXST") || label == sig("LTEX") || label == sig("LCTN") || label == sig("REGN") || label == sig("QUST") || kindOf(label).has_value(); };
		std::unordered_map<uint32_t, std::array<int, 2>> cellGrid;  // file-local CELL formId -> XCLC grid

		plugin.walk(topFilter, [&](const RecordView& r, const WalkContext& ctx) {
			if (auto kind = kindOf(r.type); kind && ctx.topLabel == r.type) {
				const uint32_t id = global(r.formId);
				if (!id)
					return;
				BaseObject b{*kind, r.flags, pluginIdx};
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						b.editorId = zstr(f);
					else if (t == sig("MODL"))
						b.model = zstr(f);
					else if (t == sig("MNAM") && *kind == BaseKind::Static && f.size() >= 4 * 260)
						for (size_t l = 0; l < 4; ++l)
							b.lod[l] = zstr(f.subspan(l * 260, 260));
					else if (t == sig("MODS"))
						b.alternates = readAlternates(f, global);
					else if (t == sig("DNAM") && *kind == BaseKind::Static && f.size() >= 8) {  // max angle (f32), MATO
						if (const uint32_t mato = rd<uint32_t>(f, 4))
							b.material = global(mato);
					} else if (t == sig("OBND") && f.size() >= 12) {
						for (size_t k = 0; k < 6; ++k)
							b.bounds[k] = rd<int16_t>(f, k * 2);
						b.hasBounds = b.bounds[3] > b.bounds[0] || b.bounds[4] > b.bounds[1] || b.bounds[5] > b.bounds[2];
					}
				});
				out.bases.emplace_back(id, std::move(b));
			} else if (r.type == sig("MATO") && ctx.topLabel == r.type) {
				const uint32_t id = global(r.formId);
				if (!id)
					return;
				MaterialObject mo;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						mo.editorId = zstr(f);
					else if (t == sig("MODL"))
						mo.model = zstr(f);
					else if (t == sig("DATA")) {
						if (f.size() >= 0x30)
							mo.singlePass = rd<uint32_t>(f, 0x2C) != 0;
						if (f.size() >= 0x34)
							mo.snowFlag = (rd<uint32_t>(f, 0x30) & 1) != 0;
					}
				});
				out.materials.emplace_back(id, std::move(mo));
			} else if (r.type == sig("TXST") && ctx.topLabel == r.type) {
				const uint32_t id = global(r.formId);
				if (!id)
					return;
				out.textureSets.emplace_back(id, readTextureSet(r.data()));
			} else if (r.type == sig("LTEX") && ctx.topLabel == r.type) {
				const uint32_t id = global(r.formId);
				if (!id)
					return;
				uint32_t set = 0;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("TNAM") && f.size() >= 4)
						set = lo.globalize(idx, rd<uint32_t>(f, 0));
				});
				out.landTextures.emplace_back(id, set);
			} else if (r.type == sig("LCTN") && ctx.topLabel == r.type) {
				const uint32_t id = global(r.formId);
				if (!id)
					return;
				Location loc;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						loc.editorId = zstr(f);
					else if (t == sig("PNAM") && f.size() >= 4)
						if (const uint32_t p = rd<uint32_t>(f, 0))
							loc.parent = lo.globalize(idx, p);
				});
				out.locations.emplace_back(id, std::move(loc));
			} else if (r.type == sig("REGN") && ctx.topLabel == r.type) {
				const uint32_t id = global(r.formId);
				if (!id)
					return;
				std::string edid;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						edid = zstr(f);
				});
				if (!edid.empty())
					out.regions.emplace_back(id, std::move(edid));
			} else if (r.type == sig("QUST") && ctx.topLabel == r.type) {
				if (r.flags & RecFlag::Deleted)
					return;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("ALFR") && f.size() >= 4) {
						if (const uint32_t ref = rd<uint32_t>(f, 0))
							if (const uint32_t g = lo.globalize(idx, ref))
								out.questRefs.push_back(g);
					} else if (t == sig("VMAD") && !f.empty()) {
						extractVmadObjectRefs(f, out.questRefs, [&](uint32_t local) { return lo.globalize(idx, local); });
					}
				});
			} else if (r.type == sig("WRLD")) {
				const uint32_t id = global(r.formId);
				if (!id)
					return;
				PluginData::World w{id, r.flags};
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("EDID"))
						w.editorId = zstr(f);
					else if (t == sig("WNAM") && f.size() >= 4)
						w.parent = global(rd<uint32_t>(f, 0));
					else if (t == sig("PNAM") && f.size() >= 2)
						w.parentFlags = rd<uint16_t>(f, 0);
					else if (t == sig("RNAM") && f.size() >= 8) {  // grid Y,X (i16), count, {ref, Y, X}
						const uint32_t n = rd<uint32_t>(f, 4);
						for (size_t k = 0; k < n && 8 + k * 8 + 8 <= f.size(); ++k)
							if (const uint32_t ref = global(rd<uint32_t>(f, 8 + k * 8)))
								w.largeRefs.push_back(ref);
					}
				});
				out.worlds.push_back(std::move(w));
			} else if (ctx.world && r.type == sig("CELL")) {
				if (r.flags & RecFlag::Deleted)
					return;
				const uint32_t world = global(ctx.world);
				if (!world)
					return;
				bool hasGrid = false;
				int32_t cx = 0, cy = 0;
				uint32_t loc = 0;
				bool hasXclr = false;
				std::vector<uint32_t> regs;
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("XCLC") && f.size() >= 8) {
						cx = rd<int32_t>(f, 0);
						cy = rd<int32_t>(f, 4);
						hasGrid = true;
					} else if (t == sig("XLCN") && f.size() >= 4) {
						if (const uint32_t l = rd<uint32_t>(f, 0))
							loc = lo.globalize(idx, l);
					} else if (t == sig("XCLR") && f.size() >= 4) {
						hasXclr = true;
						for (size_t o = 0; o + 4 <= f.size(); o += 4)
							if (const uint32_t rg = rd<uint32_t>(f, o))
								if (const uint32_t g = lo.globalize(idx, rg))
									regs.push_back(g);
					}
				});
				if (hasGrid)
					cellGrid[r.formId] = {cx, cy};
				if (hasGrid && loc)
					out.cellLocs.push_back({world, cx, cy, loc});
				if (hasGrid && hasXclr)
					out.cellRegs.push_back({world, cx, cy, std::move(regs)});
			} else if (ctx.world && r.type == sig("NAVM") && ctx.cell) {
				const uint32_t world = global(ctx.world);
				const uint32_t id = global(r.formId);
				if (world && id)
					if (const auto cg = cellGrid.find(ctx.cell); cg != cellGrid.end())
						out.cellNavms.push_back({world, id, cg->second[0], cg->second[1], (r.flags & RecFlag::Deleted) != 0});
			} else if (ctx.world && r.type == sig("REFR")) {
				const uint32_t world = global(ctx.world);
				const uint32_t id = global(r.formId);
				if (!world || !id)
					return;
				Placement p;
				p.flags = r.flags;
				p.plugin = pluginIdx;
				if (ctx.groupType == GroupType::CellTemporary && !(r.flags & RecFlag::Persistent) && ctx.cell) {
					if (const auto cit = cellGrid.find(ctx.cell); cit != cellGrid.end()) {
						p.ownerCell = cit->second;
						p.hasOwnerCell = true;
					}
				}
				forEachField(r.data(), [&](Sig t, std::span<const uint8_t> f) {
					if (t == sig("NAME") && f.size() >= 4)
						p.base = global(rd<uint32_t>(f, 0));
					else if (t == sig("DATA") && f.size() >= 24)
						for (size_t k = 0; k < 3; ++k) {
							p.pos[k] = rd<float>(f, k * 4);
							p.rot[k] = rd<float>(f, 12 + k * 4);
						}
					else if (t == sig("XSCL") && f.size() >= 4)
						p.scale = rd<float>(f, 0);
					else if (t == sig("XESP") && f.size() >= 5) {
						p.enableParent = global(rd<uint32_t>(f, 0));
						p.enableParentFlags = f[4];
					}
				});
				out.refs.push_back({world, id, p});
			} else if (ctx.world && r.type == sig("LAND")) {
				if (const uint32_t world = global(ctx.world))
					out.landWorlds.push_back(world);
			}
		});
		return out;
	}

}

namespace {
	constexpr uint32_t kPlayerRef = 0x14;

	// Placement::startsDisabled, switchable, questControlled and rootEnableParent for every ref.
	// Parents can sit in another worldspace or an interior cell (persistent refs). A parent we do
	// not read (interior XMarker or actor) counts as enabled at start and switchable; the player is
	// always enabled. A ref with BOTH InitiallyDisabled and an XESP parent is still switchable:
	// quests routinely set both on structures enabled at later stages (Civil War, Hearthfire, etc.).
	void resolveEnableState(WorldModel& m, const std::unordered_set<uint32_t>& questRefs)
	{
		std::unordered_map<uint32_t, Placement*> byId;
		for (auto& [wid, w] : m.worlds)
			for (auto& [id, p] : w.refs)
				byId.emplace(id, &p);
		enum class State : uint8_t { Pending, Visiting, Done };
		std::unordered_map<uint32_t, State> state;
		auto resolve = [&](auto& self, uint32_t id, Placement& p) -> bool {
			auto& s = state[id];
			if (s == State::Done)
				return p.startsDisabled;
			const bool own = (p.flags & RecFlag::InitiallyDisabled) != 0;
			if (s == State::Visiting)  // a cycle: fall back to the ref's own flag
				return own;
			s = State::Visiting;
			bool disabled = own;
			bool switchable = questRefs.contains(id);
			p.questControlled = switchable;
			uint32_t rootParent = 0;
			bool rootOpposite = false;
			if (p.enableParent && p.enableParent != id) {
				const bool opp = (p.enableParentFlags & 1) != 0;
				bool parentDisabled = false;
				if (p.enableParent == kPlayerRef) {
					parentDisabled = false;
					// Player is always enabled; only questControlled makes this switchable.
				} else if (auto it = byId.find(p.enableParent); it != byId.end()) {
					parentDisabled = self(self, it->first, *it->second);
					switchable = true;
					if (it->second->rootEnableParent) {
						rootParent = it->second->rootEnableParent;
						rootOpposite = it->second->rootEnableOpposite ^ opp;
					} else {
						rootParent = p.enableParent;
						rootOpposite = opp;
					}
				} else {
					switchable = true;
					rootParent = p.enableParent;
					rootOpposite = opp;
				}
				if (!own)
					disabled = opp ? !parentDisabled : parentDisabled;
			}
			p.startsDisabled = disabled;
			p.switchable = switchable;
			p.rootEnableParent = rootParent;
			p.rootEnableOpposite = rootOpposite;
			state[id] = State::Done;
			return disabled;
		};
		for (auto& [id, p] : byId)
			resolve(resolve, id, *p);
	}
}

bool isGeneratedLodPlugin(std::string_view name)
{
	const std::string n = lower(name);
	return n == "dyndolod.esm" || n == "dyndolod.esp" || n == "occlusion.esp" || n == kLodlitePluginName;
}

WorldModel build(const LoadOrder& lo, BuildStats* stats)
{
	const auto t0 = std::chrono::steady_clock::now();
	std::vector<PluginData> data(lo.size());
	parallelFor(lo.size(), 0, [&](size_t i) { data[i] = extract(lo, i); });

	WorldModel m;
	m.formKeys = esp::FormKeys(lo);
	BuildStats s;
	s.plugins = lo.size();
	std::unordered_set<uint32_t> questRefs;
	std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint64_t>> activeNavms;  // world -> navmId -> packed cell
	for (size_t pi = 0; pi < data.size(); ++pi) {  // load order: later plugins override
		auto& d = data[pi];
		if (isGeneratedLodPlugin(lo.entry(pi).plugin.name())) {
			s.skippedGenerated.push_back(lo.entry(pi).plugin.name());
			d = {};
			continue;
		}
		s.baseRecords += d.bases.size();
		s.refRecords += d.refs.size();
		s.unresolved += d.unresolved;
		for (auto& [id, b] : d.bases) {
			if (auto prev = m.bases.find(id); prev != m.bases.end()) {
				auto& old = prev->second;
				b.earlierModels = std::move(old.earlierModels);
				if (!old.model.empty() && !iequalsPath(old.model, b.model))
					b.earlierModels.insert(b.earlierModels.begin(), std::move(old.model));
				else if (!b.hasBounds && old.hasBounds) {
					b.bounds = old.bounds;
					b.hasBounds = true;
				}
				std::erase_if(b.earlierModels, [&](const std::string& s) { return iequalsPath(s, b.model); });
			}
			m.bases[id] = std::move(b);
		}
		for (auto& [id, mo] : d.materials)
			m.materials[id] = std::move(mo);
		for (auto& [id, ts] : d.textureSets)
			m.textureSets[id] = std::move(ts);
		for (auto& [id, set] : d.landTextures)
			m.landTextures[id] = set;
		for (auto& [id, loc] : d.locations)
			m.locations[id] = std::move(loc);
		for (auto& [id, edid] : d.regions)
			m.regions[id] = std::move(edid);
		for (auto& w : d.worlds) {
			s.worldOverrides.push_back(std::format("{}: {} ({} large refs)", lo.entry(pi).plugin.name(), w.editorId, w.largeRefs.size()));
			auto& ws = m.worlds[w.id];
			ws.editorId = std::move(w.editorId);
			ws.parent = w.parent;
			ws.parentFlags = w.parentFlags;
			// RNAM is per plugin, not overridden: the engine takes the lists of all master-flagged
			// plugins (the known "large refs only work from ESMs" rule).
			ws.listedLargeRefs.insert(w.largeRefs.begin(), w.largeRefs.end());
			if (lo.entry(pi).plugin.isMasterFlagged())
				ws.largeRefs.insert(w.largeRefs.begin(), w.largeRefs.end());
		}
		for (auto& cl : d.cellLocs) {
			const uint64_t ck = (uint64_t{static_cast<uint32_t>(cl.x)} << 32) | static_cast<uint32_t>(cl.y);
			m.worlds[cl.world].cellLocations[ck] = cl.location;
		}
		for (auto& cr : d.cellRegs) {
			const uint64_t ck = (uint64_t{static_cast<uint32_t>(cr.x)} << 32) | static_cast<uint32_t>(cr.y);
			m.worlds[cr.world].cellRegions[ck] = std::move(cr.regions);
		}
		for (auto& cn : d.cellNavms) {
			if (cn.deleted) {
				if (auto wit = activeNavms.find(cn.world); wit != activeNavms.end())
					wit->second.erase(cn.id);
			} else {
				const uint64_t ck = (uint64_t{static_cast<uint32_t>(cn.x)} << 32) | static_cast<uint32_t>(cn.y);
				activeNavms[cn.world][cn.id] = ck;
			}
		}
		for (auto& r : d.refs) {
			auto& ws = m.worlds[r.world];
			if (const auto prev = ws.refs.find(r.id); prev != ws.refs.end()) {
				const auto& o = prev->second;
				const float dx = o.pos[0] - r.p.pos[0], dy = o.pos[1] - r.p.pos[1], dz = o.pos[2] - r.p.pos[2];
				if (o.base != r.p.base || dx * dx + dy * dy + dz * dz > 32.0f * 32.0f)
					ws.replacedRefs.push_back({o.base, o.pos});
			}
			ws.refs[r.id] = r.p;
		}
		for (auto w : d.landWorlds)
			++m.worlds[w].landRecords;  // counts overrides too; exact LAND winners come with terrain
		questRefs.insert(d.questRefs.begin(), d.questRefs.end());
		d = {};
	}
	for (auto& [wid, navms] : activeNavms) {
		auto& cells = m.worlds[wid].navmCells;
		for (auto& [nid, ck] : navms)
			cells.insert(ck);
	}
	// The engine keeps a listed reference large only while its winning record comes from a
	// master-flagged plugin: one overridden by a plain or ESL-flagged plugin resolves to 0 in its
	// cell's large-ref list, loads only inside uGrids like any ref, and its LOD must not be hidden
	// in the large-ref ring. Matches the zero entries the engine leaves in every cell checked
	// (Restored Whiterun Defences walls, IcyFixes, Lux Via ESM-flagged so kept).
	for (auto& [wid, ws] : m.worlds)
		s.largeRefsOverridden += std::erase_if(ws.largeRefs, [&](uint32_t id) {
			const auto it = ws.refs.find(id);
			return it != ws.refs.end() && !lo.entry(it->second.plugin).plugin.isMasterFlagged();
		});
	resolveEnableState(m, questRefs);
	s.seconds = secondsSince(t0);
	if (stats)
		*stats = s;
	return m;
}

}
