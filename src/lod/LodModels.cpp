#include "LodModels.h"
#include "util/Text.h"

#include "ModelBounds.h"
#include "ModelShapes.h"
#include "Nif.h"

#include <algorithm>
#include <cmath>
#include <regex>
#include <tuple>
#include <vector>
#include <zlib.h>

namespace lodlite::lod {

namespace {
	// Folders scanned later win for the same file name (DynDOLOD's order for SSE).
	int folderRank(const std::string& path)
	{
		if (path.starts_with("meshes\\dyndolod\\")) return 4;
		if (path.starts_with("meshes\\lod\\")) return 3;
		if (path.starts_with("meshes\\dlc02\\lod\\")) return 2;
		if (path.starts_with("meshes\\dlc01\\lod\\")) return 1;
		return 0;
	}

	std::string stemOf(const std::string& path)
	{
		const auto slash = path.find_last_of("\\/");
		std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
		if (const auto dot = name.rfind('.'); dot != std::string::npos)
			name.resize(dot);
		return lower(name);
	}

	// Base stem with common generator/snow suffixes removed, to recognize same-shape renames
	// (_pgpatcher_dups\N\..., *_blend, *_snow, *_lightsn, *_heavysn) without reading NIFs.
	std::string canonicalStem(const std::string& path)
	{
		std::string s = stemOf(path);
		for (bool stripped = true; stripped;) {
			stripped = false;
			for (std::string_view suf : {"_blend", "_heavysn", "_lightsn", "_snow", "_heavy", "_light"}) {
				if (s.size() > suf.size() && s.ends_with(suf)) {
					s.resize(s.size() - suf.size());
					stripped = true;
				}
			}
		}
		return s;
	}

	// Box of a model as compared: a full model's solid shapes (as the audit reads it), a LOD model
	// without its ground-blend skirts (as chunks draw it); nullopt when unreadable or empty.
	std::optional<ModelBox> modelBox(const std::string& meshPath, const vfs::AssetSource& assets, bool lodModel)
	{
		const auto bytes = assets.read(meshPath);
		if (!bytes)
			return std::nullopt;
		auto meshes = nif::readMeshes(*bytes);
		if (!meshes)
			return std::nullopt;
		if (lodModel)
			dropGroundBlend(*meshes);
		else
			keepSolidShapes(*meshes);
		const ModelBox b = boxOf(*meshes);
		if (!b.valid())
			return std::nullopt;
		return b;
	}

	// Box IoU padded by the audit's tolerance; -1 when unreadable.
	float boxFit(const ModelBox& full, const std::optional<ModelBox>& lod)
	{
		if (!lod)
			return -1;
		return boxOverlap(full, *lod, fitTolerance(full.diagonal(), lod->diagonal()));
	}

	// A full model path as stored in MODL, as a Data path (meshes\\...).
	std::string meshesPathOf(const std::string& fullModel)
	{
		std::string path = vfs::normalizePath(fullModel);
		if (!path.starts_with("meshes\\"))
			path = "meshes\\" + path;
		return path;
	}

	// Another file replaces the path-order pick only when it fits well and clearly better: where every
	// file fits poorly (MNAM colour variants of mountains, misnamed full models) the box does not tell
	// which one looks right.
	constexpr float kFitMargin = 0.05f, kGoodFit = 0.8f;

	// Solid geometry fingerprint for matching shader-patched copies (PGPatcher) to their source
	// copy while rejecting overwritten different-geometry replacers (e.g. HPP under Nordic Stonewalls).
	struct GeomSig {
		size_t vertices = 0, triangles = 0;
		ModelBox box;
		bool valid = false;
	};

	GeomSig geomSig(const std::vector<uint8_t>& bytes)
	{
		auto meshes = nif::readMeshes(bytes);
		if (!meshes)
			return {};
		keepSolidShapes(*meshes);
		GeomSig s;
		for (const auto& m : *meshes) {
			s.vertices += m.positions.size();
			s.triangles += m.triangles.size();
		}
		s.box = boxOf(*meshes);
		s.valid = s.box.valid() && s.triangles > 0;
		return s;
	}

	bool sameGeometry(const GeomSig& a, const GeomSig& b)
	{
		if (!a.valid || !b.valid || a.vertices != b.vertices || a.triangles != b.triangles)
			return false;
		for (int k = 0; k < 3; ++k)
			if (std::abs(a.box.lo[k] - b.box.lo[k]) > 1.0f || std::abs(a.box.hi[k] - b.box.hi[k]) > 1.0f)
				return false;
		return true;
	}
}

// Level L: its own _lod_L; else the plain _lod below the first numbered model; else the
// next higher number up to 3 ("higher numbers fill lower levels"); _lod_4 only serves 3.
const LodModelIndex::Files* LodModelIndex::Set::pick(int level) const
{
	if (!numbered[level].empty())
		return &numbered[level];
	int lowest = -1;
	for (int n = 0; n <= 4; ++n)
		if (!numbered[n].empty()) { lowest = n; break; }
	if (!plain.empty() && (lowest < 0 ? level <= 2 : level < lowest))
		return &plain;
	for (int n = level + 1; n <= 3; ++n)
		if (!numbered[n].empty())
			return &numbered[n];
	if (level == 3 && !numbered[4].empty())
		return &numbered[4];
	return nullptr;
}

LodModelIndex LodModelIndex::build(const vfs::AssetSource& assets, bool pickByFit)
{
	struct Found {
		std::string path;
		int rank;
	};
	std::vector<Found> found;
	assets.listFiles("meshes", [&](const std::string& p) {
		if (p.ends_with(".nif") && p.find("_lod") != std::string::npos)
			found.push_back({p, folderRank(p)});
	});
	std::ranges::sort(found, [](const Found& a, const Found& b) { return std::tie(a.rank, a.path) < std::tie(b.rank, b.path); });  // same order every run

	// name[_CRC32]_lod[_N | N]
	static const std::regex re(R"(^(.+?)(?:_([0-9a-f]{8}))?_lod(?:_?([0-4]))?$)");
	// name[_CRC32]passthru_lod: DynDOLOD's 3D tree LOD models (the plain pattern above took them
	// as models of a full model named "...passthru", which none is)
	static const std::regex treeRe(R"(^(.+?)(?:_([0-9a-f]{8}))?passthru_lod$)");
	LodModelIndex idx;
	idx.pickByFit_ = pickByFit;
	for (auto& f : found) {
		const std::string stem = stemOf(f.path);
		std::smatch m;
		if (std::regex_match(stem, m, treeRe)) {
			if (m[1].str().ends_with("_dyndolod"))
				continue;
			auto& e = idx.tree3d_[m[1].str()];
			Files& files = (m[2].matched ? e.crc[static_cast<uint32_t>(std::stoul(m[2].str(), nullptr, 16))] : e.any).plain;
			if (!files.empty() && folderRank(files.back()) < f.rank)  // a higher folder overrides
				files.clear();
			files.push_back(f.path);
			++idx.tree3dFiles_;
			continue;
		}
		if (!std::regex_match(stem, m, re) || m[1].str().ends_with("_dyndolod"))
			continue;
		auto& e = idx.byName_[m[1].str()];
		Set& set = m[2].matched ? e.crc[static_cast<uint32_t>(std::stoul(m[2].str(), nullptr, 16))] : e.any;
		Files& files = m[3].matched ? set.numbered[m[3].str()[0] - '0'] : set.plain;
		if (!files.empty() && folderRank(files.back()) < f.rank)  // a higher folder overrides
			files.clear();
		files.push_back(f.path);
		++idx.files_;
	}
	return idx;
}

const std::vector<uint32_t>& LodModelIndex::copyCrcs(const std::string& meshPath, const vfs::AssetSource& assets) const
{
	{
		std::lock_guard lock(crcs_->mutex);
		if (auto it = crcs_->byPath.find(meshPath); it != crcs_->byPath.end()) {
			(void)assets.copiesStamp(meshPath);  // ensure per-world dependency trackers record all-copies dep on cache hit
			return it->second;
		}
	}
	std::vector<uint32_t> crcs;
	std::vector<uint8_t> winBytes;
	std::optional<GeomSig> winSig;
	size_t copyIdx = 0;
	assets.forEachCopy(meshPath, [&](const std::vector<uint8_t>& b) {
		const uint32_t c = static_cast<uint32_t>(crc32(0, b.data(), static_cast<uInt>(b.size())));
		if (copyIdx++ == 0) {
			crcs.push_back(c);
			winBytes = b;
			return;
		}
		if (!winSig) {
			winSig = geomSig(winBytes);
			winBytes.clear();
		}
		if (sameGeometry(*winSig, geomSig(b)))
			crcs.push_back(c);
	});
	std::lock_guard lock(crcs_->mutex);
	return crcs_->byPath.try_emplace(meshPath, std::move(crcs)).first->second;  // node-based: reference stays valid
}

std::optional<ModelBox> LodModelIndex::box(const std::string& meshPath, bool lodModel, const vfs::AssetSource& assets) const
{
	const std::string key = (lodModel ? "L|" : "F|") + meshPath;
	{
		std::lock_guard lock(fits_->mutex);
		if (auto it = fits_->boxes.find(key); it != fits_->boxes.end())
			return it->second;
	}
	auto b = modelBox(meshPath, assets, lodModel);  // outside the lock; a racing thread's copy is dropped
	std::lock_guard lock(fits_->mutex);
	return fits_->boxes.try_emplace(key, std::move(b)).first->second;
}

const std::string& LodModelIndex::choose(const std::string& fullModel, const Files& files, const vfs::AssetSource& assets) const
{
	if (files.size() == 1 || !pickByFit_)
		return files.back();
	const std::string meshPath = meshesPathOf(fullModel);
	const std::string key = meshPath + "|" + files.back();
	{
		std::lock_guard lock(fits_->mutex);
		if (auto it = fits_->picked.find(key); it != fits_->picked.end())
			return it->second;
	}
	// Outside the lock: a racing thread computes the same pick.
	size_t best = files.size() - 1;
	float pathOrderFit = -1, bestFit = -1;
	if (const auto full = box(meshPath, false, assets)) {
		pathOrderFit = bestFit = boxFit(*full, box(files.back(), true, assets));
		for (size_t i = 0; i + 1 < files.size(); ++i)
			if (const float f = boxFit(*full, box(files[i], true, assets)); f >= kGoodFit && f > bestFit + kFitMargin) {
				bestFit = f;
				best = i;
			}
	}
	std::lock_guard lock(fits_->mutex);
	const auto [it, added] = fits_->picked.try_emplace(key, files[best]);
	if (added) {
		++fits_->stats.several;
		if (best + 1 != files.size())
			fits_->stats.changed.push_back({meshPath, files.back(), files[best], pathOrderFit, bestFit});
	}
	return it->second;  // node-based: reference stays valid
}

LodModelIndex::FitStats LodModelIndex::fitStats() const
{
	std::lock_guard lock(fits_->mutex);
	FitStats s = fits_->stats;
	std::ranges::sort(s.changed, [](const FitChange& a, const FitChange& b) { return std::tie(a.fullModel, a.pathOrder) < std::tie(b.fullModel, b.pathOrder); });
	return s;
}

std::optional<std::string> LodModelIndex::find(const std::string& fullModel, int level, const vfs::AssetSource& assets) const
{
	return findIn(byName_, fullModel, level, assets);
}

std::optional<std::string> LodModelIndex::findTree3d(const std::string& fullModel, const vfs::AssetSource& assets) const
{
	return findIn(tree3d_, fullModel, 0, assets);  // plain sets: level 0 picks them
}

std::optional<std::string> LodModelIndex::findIn(const std::unordered_map<std::string, Entry>& map, const std::string& fullModel, int level, const vfs::AssetSource& assets) const
{
	if (fullModel.empty())
		return std::nullopt;
	auto it = map.find(stemOf(fullModel));
	if (it == map.end())
		return std::nullopt;
	if (!it->second.crc.empty())
		for (uint32_t crc : copyCrcs(meshesPathOf(fullModel), assets))
			if (auto c = it->second.crc.find(crc); c != it->second.crc.end())
				if (const Files* p = c->second.pick(level))
					return choose(fullModel, *p, assets);
	if (const Files* p = it->second.any.pick(level))
		return choose(fullModel, *p, assets);
	return std::nullopt;
}

std::vector<std::string> LodModelIndex::findAll(const std::string& fullModel, int level, const vfs::AssetSource& assets) const
{
	std::vector<std::string> out;
	if (fullModel.empty())
		return out;
	auto it = byName_.find(stemOf(fullModel));
	if (it == byName_.end())
		return out;
	auto push = [&](const std::string& path) {
		if (!std::ranges::contains(out, path))
			out.push_back(path);
	};
	if (!it->second.crc.empty())
		for (uint32_t crc : copyCrcs(meshesPathOf(fullModel), assets))
			if (auto c = it->second.crc.find(crc); c != it->second.crc.end())
				if (const Files* p = c->second.pick(level))
					push(choose(fullModel, *p, assets));
	if (const Files* p = it->second.any.pick(level))
		push(choose(fullModel, *p, assets));
	return out;
}

bool LodModelIndex::fitsEarlier(const std::string& fullModel, const std::string& earlierModel, const std::string& lodPath, const vfs::AssetSource& assets) const
{
	if (fullModel.empty() || canonicalStem(fullModel) == canonicalStem(earlierModel))
		return true;
	const auto full = box(meshesPathOf(fullModel), false, assets);
	const auto lod = box(meshesPathOf(lodPath), true, assets);
	if (!full || !lod)
		return true;
	const float pad = fitTolerance(full->diagonal(), lod->diagonal());
	return boxOverlap(*full, *lod, pad) >= 0.55f || boxContained(*lod, *full, pad) >= 0.80f;
}

}
