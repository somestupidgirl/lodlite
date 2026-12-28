#include "DynamicLod.h"

#include "AutoLod.h"
#include "util/Files.h"
#include "util/Text.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <regex>
#include <set>
#include <span>
#include <tuple>
#include <zlib.h>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	constexpr float kDistNear = 24576.0f;     // 6 cells (campfires, lanterns, small banners/rapids)
	constexpr float kDistMid = 40960.0f;      // 10 cells (waterwheels, medium switchables, small waterfalls)
	constexpr float kDistGlow = 49152.0f;     // 12 cells (window glow overlays)
	constexpr float kDistFar = 65536.0f;      // 16 cells (windmills, rotors, ships, waterfalls, major quest landmarks)
	constexpr float kDistVeryFar = 81920.0f;  // 20 cells (tall waterfalls visible across basins/valleys)

	std::string stripMeshesPrefix(std::string_view path)
	{
		std::string s = vfs::normalizePath(path);
		if (s.starts_with("meshes\\"))
			s.erase(0, 7);
		return s;
	}

	std::string withMeshesPrefix(std::string_view path)
	{
		std::string s = vfs::normalizePath(path);
		if (!s.starts_with("meshes\\"))
			s = "meshes\\" + s;
		return s;
	}

	std::string stemOf(std::string_view path)
	{
		const size_t slash = path.find_last_of("\\/");
		std::string s = lower(slash == std::string_view::npos ? path : path.substr(slash + 1));
		if (const size_t dot = s.rfind('.'); dot != std::string::npos)
			s.resize(dot);
		return s;
	}

	bool containsAny(std::string_view text, std::initializer_list<std::string_view> needles)
	{
		for (auto n : needles)
			if (text.find(n) != std::string_view::npos)
				return true;
		return false;
	}

	bool isMarkerModel(std::string_view model)
	{
		if (model.empty())
			return true;
		const std::string p = stripMeshesPrefix(model);
		const std::string_view name = std::string_view(p).substr(p.find_last_of('\\') + 1);
		return p.starts_with("markers\\") || name.starts_with("marker") || name.starts_with("xmarker") ||
			name.find("editormarker") != std::string_view::npos;
	}

	// Ambient particle/fog/critter/clutter emitters that should not be promoted as standalone dynamic LOD.
	bool isAmbientFxClutter(std::string_view model)
	{
		const std::string p = lower(stripMeshesPrefix(model));
		if (p.starts_with("sky\\") || p.find("\\sky\\") != std::string::npos ||
			p.starts_with("magic\\") || p.starts_with("traps\\") ||
			p.starts_with("farmhousechimneys\\") || p.starts_with("yamadori\\rainbows\\"))
			return true;
		return containsAny(p, {
			"cloud", "fxfog", "fogfx", "fxmist", "fxamb", "fxsteam", "fxinsect", "fxleaves", "fxbird",
			"fxdust", "fxsmoke", "fxspores", "fxsnow", "fxash", "fxmoth", "fxbutterfly", "fxfish",
			"fxhawk", "fxbat", "fxflies", "critter", "fxlightbeam", "fxsunbeam", "fxbeam",
			"fxrapids", "fxslowflow", "fxcreek", "fxwaterfallspray", "fxwaterfallmist", "fxwaterfallsplash",
			"fxsplash", "rtleaves", "driftleaves", "falling", "rainbow",
			"powerword", "sropefestivalline", "rockcairnbanner"
		});
	}

	bool isSmallSwitchableClutter(std::string_view model)
	{
		const std::string p = lower(stripMeshesPrefix(model));
		return p.starts_with("landscape\\plants\\") || p.starts_with("clutter\\hay\\") ||
			p.find("civilwarrubble") != std::string::npos || p.find("roadchunks") != std::string::npos;
	}

	bool isWaterfallOrStream(std::string_view model)
	{
		const std::string p = lower(stripMeshesPrefix(model));
		return containsAny(p, {
			"waterfall", "cascade", "tundrastream", "water1024", "mineralpool", "falls"
		});
	}

	bool isKeyAnimatedLandmark(std::string_view model)
	{
		const std::string p = lower(stripMeshesPrefix(model));
		return containsAny(p, {
			"windmillfan", "swindmill", "rbfarmhousewindmill", "waterwheel", "rotor", "waterfall",
			"cascade", "lighthouse", "ship", "longboat", "banner", "flag", "campfire", "brazier",
			"bonfire", "pyre", "beacon", "drawbridge", "portcullis"
		});
	}

	bool isFarLandmark(std::string_view model, float size)
	{
		if (size >= 1400.0f)
			return true;
		const std::string p = lower(stripMeshesPrefix(model));
		return containsAny(p, {
			"windmillfan", "swindmill", "rbfarmhousewindmill", "rotor", "waterwheel",
			"lighthouse", "ship", "longboat", "waterfall", "cascade", "bonfire", "beacon"
		});
	}

	float distanceFor(std::string_view model, float size, bool switchable)
	{
		const std::string p = lower(stripMeshesPrefix(model));
		if (size >= 900.0f && containsAny(p, {"waterfall", "cascade"}))
			return kDistVeryFar;
		if (isFarLandmark(model, size))
			return kDistFar;
		if (size >= 450.0f || (switchable && size >= 300.0f))
			return kDistMid;
		return kDistNear;
	}

	// Rank for *glow_lod[_N].nif: lower is better (finest level preferred: _0, _1, _2, plain).
	int glowRank(std::string_view stem)
	{
		if (stem.ends_with("_lod_0")) return 0;
		if (stem.ends_with("_lod_1")) return 1;
		if (stem.ends_with("_lod_2")) return 2;
		if (stem.ends_with("_lod")) return 3;
		return 4;
	}
}

DynamicModelIndex DynamicModelIndex::build(const vfs::AssetSource& assets)
{
	DynamicModelIndex idx;
	std::vector<std::string> files;
	assets.listFiles("meshes", [&](const std::string& p) {
		if (p.ends_with(".nif"))
			files.push_back(p);
	});
	std::ranges::sort(files);

	// 1) <stem>[_<CRC32>]_dyndolod_lod.nif
	static const std::regex dynRe(R"(^(.+?)(?:_([0-9a-f]{8}))?_dyndolod_lod$)");
	// 2) <stem>glow_lod[_0-2].nif
	static const std::regex glowRe(R"(^(.+?)glow_lod(?:_([0-2]))?$)");

	std::unordered_map<std::string, int> glowBestRank;
	for (const auto& p : files) {
		const std::string stem = stemOf(p);
		std::smatch m;
		if (std::regex_match(stem, m, dynRe)) {
			auto& set = idx.dynamicByStem_[m[1].str()];
			const std::string rel = stripMeshesPrefix(p);
			if (m[2].matched)
				set.crc[static_cast<uint32_t>(std::stoul(m[2].str(), nullptr, 16))] = rel;
			else
				set.any = rel;
			++idx.dynamicFiles_;
		} else if (std::regex_match(stem, m, glowRe)) {
			const std::string baseStem = m[1].str();
			const int r = glowRank(stem);
			auto it = glowBestRank.find(baseStem);
			if (it == glowBestRank.end() || r < it->second) {
				glowBestRank[baseStem] = r;
				idx.glowByStem_[baseStem] = stripMeshesPrefix(p);
				if (it == glowBestRank.end())
					++idx.glowFiles_;
			}
		} else if (p.starts_with("meshes\\dyndolod\\lod\\") && stem.find("_lod") == std::string::npos) {
			// Standalone animated LODs shipped under DynDOLOD\lod\ (e.g. solituderotor.nif).
			auto& set = idx.dynamicByStem_[stem];
			if (set.any.empty()) {
				set.any = stripMeshesPrefix(p);
				++idx.dynamicFiles_;
			}
		}
	}
	return idx;
}

const std::vector<uint32_t>& DynamicModelIndex::copyCrcs(const std::string& meshPath, const vfs::AssetSource& assets) const
{
	{
		std::lock_guard lock(cache_->mutex);
		if (auto it = cache_->crc.find(meshPath); it != cache_->crc.end()) {
			(void)assets.copiesStamp(meshPath);  // ensure per-world dependency trackers record all-copies dep on cache hit
			return it->second;
		}
	}
	std::vector<uint32_t> crcs;
	try {
		assets.forEachCopy(meshPath, [&](const std::vector<uint8_t>& b) {
			crcs.push_back(static_cast<uint32_t>(crc32(0, b.data(), static_cast<uInt>(b.size()))));
		});
	} catch (...) {
	}
	std::lock_guard lock(cache_->mutex);
	return cache_->crc.try_emplace(meshPath, std::move(crcs)).first->second;
}

std::optional<std::string> DynamicModelIndex::findDynamicLod(const std::string& fullModel, const vfs::AssetSource& assets) const
{
	if (fullModel.empty())
		return std::nullopt;
	const auto it = dynamicByStem_.find(stemOf(fullModel));
	if (it == dynamicByStem_.end())
		return std::nullopt;
	if (!it->second.crc.empty()) {
		for (uint32_t c : copyCrcs(withMeshesPrefix(fullModel), assets))
			if (auto ci = it->second.crc.find(c); ci != it->second.crc.end())
				return ci->second;
	}
	if (!it->second.any.empty())
		return it->second.any;
	return std::nullopt;
}

std::optional<std::string> DynamicModelIndex::findGlowLod(const std::string& fullModel) const
{
	if (fullModel.empty())
		return std::nullopt;
	const auto it = glowByStem_.find(stemOf(fullModel));
	if (it == glowByStem_.end())
		return std::nullopt;
	return it->second;
}

nif::NifAnimationInfo DynamicModelIndex::inspect(const std::string& meshPath, const vfs::AssetSource& assets) const
{
	const std::string key = withMeshesPrefix(meshPath);
	{
		std::lock_guard lock(cache_->mutex);
		if (auto it = cache_->anim.find(key); it != cache_->anim.end())
			return it->second;
	}
	nif::NifAnimationInfo info;
	try {
		if (auto bytes = assets.read(key))
			info = nif::inspectAnimation(*bytes);
	} catch (...) {
	}
	std::lock_guard lock(cache_->mutex);
	return cache_->anim.try_emplace(key, info).first->second;
}

DynamicSelection collectDynamicRefs(const world::WorldModel& model, const world::Worldspace& world,
	const std::vector<ChildWorldLod>& merged, const LodModelIndex* lodModels,
	const DynamicModelIndex& dynamicModels, const vfs::AssetSource& assets)
{
	DynamicSelection sel;
	sel.assets = &assets;
	const auto refs = worldRefs(&world, merged);
	const ParentTwins twins(model, &world, refs);

	auto findDynForBase = [&](const world::BaseObject& base) -> std::optional<std::string> {
		if (auto p = dynamicModels.findDynamicLod(base.model, assets))
			return p;
		for (const auto& earlier : base.earlierModels)
			if (auto e = dynamicModels.findDynamicLod(earlier, assets))
				return e;
		return std::nullopt;
	};

	auto findGlowForBase = [&](const world::BaseObject& base) -> std::optional<std::string> {
		if (auto p = dynamicModels.findGlowLod(base.model))
			return p;
		for (const auto& earlier : base.earlierModels)
			if (auto e = dynamicModels.findGlowLod(earlier))
				return e;
		return std::nullopt;
	};

	for (const auto& cr : refs) {
		const world::Placement& r = *cr.ref;
		if (r.flags & esp::RecFlag::Deleted)
			continue;
		const auto bit = model.bases.find(r.base);
		if (bit == model.bases.end())
			continue;
		const world::BaseObject& base = bit->second;
		if (base.model.empty() || isMarkerModel(base.model))
			continue;
		const bool isChildWorld = cr.world != &world;
		if (!isChildWorld && r.isFullLod())
			continue;
		if (!isChildWorld && r.hasOwnerCell) {
			const auto posCell = r.cell();
			if (std::abs(posCell[0] - r.ownerCell[0]) > 2 || std::abs(posCell[1] - r.ownerCell[1]) > 2)
				continue;
		}
		if (isChildWorld && (isChildRoadModel(base.model) || isChildLodProxyModel(base.model) || (r.alwaysPresent() && twins.contains(&r))))
			continue;

		const bool isCand = objectLodCandidate(base.kind);
		const bool isLight = base.kind == world::BaseKind::Light;
		if (!isCand && !isLight)
			continue;

		const auto dynLod = findDynForBase(base);
		const auto glowLod = isCand ? findGlowForBase(base) : std::nullopt;

		const uint32_t stateFlags =
			(r.switchable ? DynamicFlag::Switchable : 0u) |
			(r.rootEnableOpposite ? DynamicFlag::ParentOpposite : 0u) |
			(r.startsDisabled ? DynamicFlag::StartsDisabled : 0u) |
			(isChildWorld ? DynamicFlag::ChildWorld : 0u);

		// 1. Companion night-glow window overlay (*glow_lod*.nif): layers over static building LOD.
		if (glowLod) {
			DynamicEntry g;
			g.refId = cr.id;
			g.baseId = r.base;
			g.parentId = r.rootEnableParent;
			g.flags = stateFlags | DynamicFlag::NightGlow;
			g.maxDist = kDistGlow;
			g.model = *glowLod;
			g.lodModel = true;
			g.ref = &r;
			sel.entries.push_back(std::move(g));
			++sel.stats.nightGlow;
		}

		// 2. Switchable / quest-stage worldstate refs (XESP enable parent != player, or QUST ALFR/VMAD).
		// Pure InitiallyDisabled refs with no parent and no quest reference are permanently mod-disabled
		// (the standard UDR-safe removal pattern) and stay out of both static and dynamic LOD.
		if (r.switchable) {
			if (isLight && !dynLod)
				continue;
			if (base.kind == world::BaseKind::Flora)
				continue;
			// Only keep switchable refs that would actually be visible past uGrids (have a LOD model,
			// dynamic LOD model, or meaningful physical size).
			const bool hasShippedLod = lodModels && chooseLodModel(base, 0, lodModels, assets).has_value();
			const auto fullInfo = dynamicModels.inspect(base.model, assets);
			if (!fullInfo.readable && !dynLod)
				continue;
			const float size = fullInfo.diagonal * r.scale;
			const float minSize = base.kind == world::BaseKind::Tree ? 384.0f : 512.0f;
			if (!dynLod && !hasShippedLod && size < minSize)
				continue;
			if (!dynLod && (isAmbientFxClutter(base.model) || isSmallSwitchableClutter(base.model)))
				continue;

			DynamicEntry e;
			e.refId = cr.id;
			e.baseId = r.base;
			e.parentId = r.rootEnableParent;
			e.flags = stateFlags | DynamicFlag::Switchable;
			if (dynLod) {
				e.model = *dynLod, e.lodModel = true;
				const auto dynInfo = dynamicModels.inspect(*dynLod, assets);
				if (dynInfo.animated)
					e.flags |= DynamicFlag::Animated;
				e.maxDist = distanceFor(base.model, std::max(size, dynInfo.diagonal * r.scale), true);
			} else {
				e.model = stripMeshesPrefix(base.model);
				e.flags |= DynamicFlag::UseBaseSwaps;
				if (fullInfo.animated && base.kind != world::BaseKind::Tree)
					e.flags |= DynamicFlag::Animated;
				e.maxDist = distanceFor(base.model, size, true);
			}
			e.ref = &r;
			sel.entries.push_back(std::move(e));
			sel.staticExclusions.insert(cr.id);
			++sel.stats.switchable;
			continue;
		}

		if (r.startsDisabled)
			continue;

		// 3. Always-present animated / effect refs (windmills, waterwheels, waterfalls, ships, fires).
		if (base.kind == world::BaseKind::Tree || base.kind == world::BaseKind::Flora)
			continue;

		if (dynLod) {
			if (isAmbientFxClutter(base.model))
				continue;
			const auto dynInfo = dynamicModels.inspect(*dynLod, assets);
			if (!dynInfo.readable)
				continue;
			const float size = dynInfo.diagonal * r.scale;
			// Keep waterfalls, fires, rotors, streams, and bright lanterns; drop tiny indoor clutter.
			if (size < 64.0f && !dynInfo.hasEffect && !dynInfo.hasGlow && !isKeyAnimatedLandmark(base.model))
				continue;
			DynamicEntry e;
			e.refId = cr.id;
			e.baseId = r.base;
			e.flags = (isChildWorld ? DynamicFlag::ChildWorld : 0u) |
				(dynInfo.animated ? DynamicFlag::Animated : 0u);
			e.model = *dynLod, e.lodModel = true;
			e.maxDist = distanceFor(base.model, size, false);
			e.ref = &r;
			sel.entries.push_back(std::move(e));
			sel.staticExclusions.insert(cr.id);
			++sel.stats.animated;
			continue;
		}

		// Mod-added or vanilla animated full models with no _dyndolod_lod.nif (e.g. windmills, waterwheels,
		// animated ships, banners). Only STAT / MSTT / ACTI with meaningful physical size.
		if (base.kind != world::BaseKind::Static && base.kind != world::BaseKind::MovableStatic && base.kind != world::BaseKind::Activator)
			continue;
		if (isAmbientFxClutter(base.model))
			continue;
		{
			const std::string norm = lower(stripMeshesPrefix(base.model));
			// Skip lanterns (moth patches add tiny animations to hundreds of lanterns), rocks/plants,
			// and the interactive grain-mill grinder (farmhousewindmill.nif; sails are farmhousewindmillfan*.nif).
			if (norm.starts_with("clutter\\lanterns\\") || norm.starts_with("landscape\\plants\\") ||
				norm.starts_with("landscape\\rocks\\") || norm.ends_with("\\farmhousewindmill.nif"))
				continue;
		}
		const auto fullInfo = dynamicModels.inspect(base.model, assets);
		const bool waterFeature = (fullInfo.hasWater || fullInfo.hasEffect) && isWaterfallOrStream(base.model);
		if (!fullInfo.readable || (!fullInfo.animated && !waterFeature))
			continue;
		const float size = fullInfo.diagonal * r.scale;
		const float minAnimSize = (isKeyAnimatedLandmark(base.model) || waterFeature) ? 128.0f : 450.0f;
		if (size < minAnimSize)
			continue;

		DynamicEntry e;
		e.refId = cr.id;
		e.baseId = r.base;
		e.flags = (isChildWorld ? DynamicFlag::ChildWorld : 0u) |
			(fullInfo.animated ? DynamicFlag::Animated : 0u) | DynamicFlag::UseBaseSwaps;
		e.model = stripMeshesPrefix(base.model);
		e.maxDist = distanceFor(base.model, size, false);
		e.ref = &r;
		sel.entries.push_back(std::move(e));
		sel.staticExclusions.insert(cr.id);
		++sel.stats.animated;
	}

	sel.stats.total = sel.entries.size();
	sel.stats.excludedFromStatic = sel.staticExclusions.size();
	return sel;
}

std::string dynamicListPath(std::string_view world)
{
	return std::format("lodlite\\{}.dynamic", vfs::normalizePath(world));
}

namespace {
	// meshes-relative folder of a world's spherenormals copies.
	std::string sphereCopyFolder(std::string_view world) { return std::format("lodlite\\dynamic\\{}", vfs::normalizePath(world)); }

	// The spherenormals copies the entries need, written when changed (model, lower-case -> copy,
	// meshes-relative); the folder's other files are deleted.
	std::unordered_map<std::string, std::string> writeSphereNormalCopies(const fs::path& out, std::string_view world, const DynamicSelection& sel,
		const vfs::AssetSource& assets)
	{
		std::unordered_map<std::string, std::string> copies;
		std::unordered_set<std::string> seen;
		std::set<fs::path> keep;
		for (const auto& e : sel.entries) {
			const std::string model = lower(e.model);
			if (!e.lodModel || !seen.insert(model).second)
				continue;
			const auto bytes = assets.read("meshes\\" + model);
			if (!bytes)
				continue;
			const auto parts = nif::readMeshes(*bytes);
			if (!parts || std::ranges::none_of(*parts, [](const nif::Mesh& m) { return (ShapeTokens::of(m.name) & ShapeTokens::SphereNormals) != 0; }))
				continue;
			const auto copy = nif::withSphereNormals(*bytes, sphereNormalsCentre(*parts));
			if (!copy)
				continue;
			std::string rel = std::format("{}\\{}", sphereCopyFolder(world), model);
			const fs::path file = pathBelow(out, "meshes\\" + rel);
			if (readBytes(file) != *copy)
				replaceFile(file, std::span<const uint8_t>(*copy));
			keep.insert(file.lexically_normal());
			copies.emplace(model, std::move(rel));
		}
		std::error_code ec;
		const fs::path folder = pathBelow(out, "meshes\\" + sphereCopyFolder(world));
		std::vector<fs::path> files, dirs;
		for (auto it = fs::recursive_directory_iterator(folder, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
			(it->is_directory(ec) ? dirs : files).push_back(it->path());
		for (const auto& f : files)
			if (!keep.contains(f.lexically_normal()))
				fs::remove(f, ec);
		std::ranges::sort(dirs, std::greater{}, [](const fs::path& d) { return d.native().size(); });  // deepest first
		for (const auto& d : dirs)
			fs::remove(d, ec);  // only when empty
		fs::remove(folder, ec);
		return copies;
	}
}

DynamicStats writeDynamicList(const fs::path& out, const world::WorldModel& model, std::string_view world,
	const DynamicSelection& sel, const RotationConvention& rotation)
{
	DynamicStats st = sel.stats;
	const auto copies = sel.assets ? writeSphereNormalCopies(out, world, sel, *sel.assets) : std::unordered_map<std::string, std::string>{};
	st.sphereNormalModels = copies.size();
	auto listedModel = [&](const DynamicEntry& e) -> const std::string& {
		if (!e.lodModel || copies.empty())
			return e.model;
		const auto it = copies.find(lower(e.model));
		return it == copies.end() ? e.model : it->second;
	};
	struct Line {
		std::array<int, 2> cell;
		uint64_t key;
		uint32_t flags;
		std::string text;
	};
	std::vector<Line> lines;
	lines.reserve(sel.entries.size());
	for (const auto& e : sel.entries) {
		const auto refKey = model.formKeys.name(e.refId);
		const auto baseKey = model.formKeys.name(e.baseId);
		if (!refKey || !baseKey || !e.ref) {
			++st.unnamed;
			continue;
		}
		std::string parentPlugin = "-";
		uint32_t parentLocal = 0;
		if (e.parentId) {
			if (const auto pk = model.formKeys.name(e.parentId)) {
				parentPlugin = pk->plugin;
				parentLocal = pk->local;
			}
		}
		const auto c = e.ref->cell();
		const Mat3 m = rotationMatrix(e.ref->rot, rotation);
		lines.push_back({c, model.formKeys.of(e.refId), e.flags,
			std::format("{}\t{:06X}\t{}\t{:06X}\t{}\t{:06X}\t{}\t{:.0f}\t{}\t{} {} {} {} {} {} {} {} {} {} {} {} {} {} {}\n",
				refKey->plugin, refKey->local, baseKey->plugin, baseKey->local, parentPlugin, parentLocal,
				e.flags, e.maxDist, listedModel(e),
				c[0], c[1], e.ref->pos[0], e.ref->pos[1], e.ref->pos[2],
				m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2], m[2][0], m[2][1], m[2][2], e.ref->scale)});
	}
	std::ranges::sort(lines, {}, [](const Line& l) { return std::tie(l.cell, l.key, l.flags, l.text); });

	std::string text = std::format("{}\n", kDynamicListHeader);
	for (const auto& l : lines)
		text += l.text;

	const fs::path file = pathBelow(out, dynamicListPath(world));
	if (readText(file) == text)
		return st;
	replaceFile(file, text);
	st.written = true;
	return st;
}

bool removeDynamicList(const fs::path& out, std::string_view world)
{
	std::error_code ec;
	fs::remove_all(pathBelow(out, "meshes\\" + sphereCopyFolder(world)), ec);
	return fs::remove(pathBelow(out, dynamicListPath(world)), ec);
}

bool dynamicListCurrent(const fs::path& out, std::string_view world)
{
	const std::string text = readText(pathBelow(out, dynamicListPath(world)));
	if (text.empty())
		return false;
	// The model is the 9th tab-separated field; lodlite's own (spherenormals copies) must be on disk.
	std::error_code ec;
	size_t start = text.find('\n');  // after the header
	while (start != std::string::npos && start + 1 < text.size()) {
		const size_t end = text.find('\n', start + 1);
		const std::string_view line(text.data() + start + 1, (end == std::string::npos ? text.size() : end) - start - 1);
		std::vector<std::string_view> fields;
		for (size_t f = 0; f <= line.size();) {
			const size_t t = std::min(line.find('\t', f), line.size());
			fields.push_back(line.substr(f, t - f));
			f = t + 1;
		}
		if (fields.size() > 8 && fields[8].starts_with("lodlite\\") && !fs::exists(pathBelow(out, std::format("meshes\\{}", fields[8])), ec))
			return false;
		start = end;
	}
	return true;
}

}
