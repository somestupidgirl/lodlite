#pragma once
// LOD models found by file name, the convention LOD resource mods are built for:
// any meshes\\...\\<full model name>[_<CRC32>]_lod[_N].nif. N is the LOD level
// (0 = 4 cells, 1 = 8, 2 = 16, 3 = 32); see LodModels.cpp for how levels are filled.
// DynDOLOD's 3D tree LOD models (<full model>[_<CRC32>]passthru_lod.nif, hybrid ones too) are
// kept apart (findTree3d): they serve ultra tree LOD only.
#include "ModelBounds.h"
#include "vfs/AssetSource.h"

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lodlite::lod {

class LodModelIndex {
public:
	// pickByFit: when one slot has several files (see find), the one whose box best fits the full
	// model; false: the last in path order.
	static LodModelIndex build(const vfs::AssetSource& assets, bool pickByFit);

	// LOD model (Data-relative path) for a full model path as stored in MODL, or nullopt.
	// Reads the full model only when CRC-specific LOD models exist for its name. An earlier
	// copy's CRC matches only when its solid geometry (vertex/triangle count and bounds) matches
	// the winning copy, so shader patchers (PGPatcher) still match while overwritten mesh
	// replacers (e.g. HPP beneath Nordic Stonewalls) cannot hijack a newer replacer. Several files
	// of the highest folder rank for one slot: with pickByFit the one whose bounding box overlaps
	// the full model's most (FitPick), else the last in path order. Thread-safe.
	std::optional<std::string> find(const std::string& fullModel, int level, const vfs::AssetSource& assets) const;
	// All distinct LOD model candidates for fullModel at level in priority order (CRC matches
	// first, followed by the non-CRC fallback), so callers can fall back when a CRC-matched LOD
	// references missing/TexGen-only textures. Thread-safe.
	std::vector<std::string> findAll(const std::string& fullModel, int level, const vfs::AssetSource& assets) const;

	// 3D tree LOD model for a full tree model: <name>_<CRC32>passthru_lod.nif whose CRC matches a
	// copy of the full model, else <name>passthru_lod.nif; the same model at every level. Thread-safe.
	std::optional<std::string> findTree3d(const std::string& fullModel, const vfs::AssetSource& assets) const;
	// True when a LOD model found via an overridden earlier MODL still fits the winning fullModel
	// (same geometry renamed by a patcher/snow variant, or bounding box overlaps/stays inside
	// fullModel). Rejects stale vanilla LODs when a mod replaces a mesh with a different shape/size.
	bool fitsEarlier(const std::string& fullModel, const std::string& earlierModel, const std::string& lodPath, const vfs::AssetSource& assets) const;

	size_t names() const { return byName_.size(); }
	size_t files() const { return files_; }
	size_t tree3dFiles() const { return tree3dFiles_; }

	// (Full model, slot) pairs looked up that had several files to pick from, and the ones where the
	// fit chose another file than the last in path order (lookups whose result is not drawn count too:
	// the auto-LOD and finer-level checks, file-name matches MNAM overrides).
	struct FitChange {
		std::string fullModel, pathOrder, picked;
		float pathOrderFit = 0, pickedFit = 0;
	};
	struct FitStats {
		size_t several = 0;
		std::vector<FitChange> changed;  // sorted by full model, then path-order file
	};
	FitStats fitStats() const;

private:
	using Files = std::vector<std::string>;  // files of the highest folder rank, in path order
	struct Set {
		std::array<Files, 5> numbered;  // _lod_0 .. _lod_4
		Files plain;                    // _lod
		const Files* pick(int level) const;
	};
	struct Entry {
		Set any;                                // no CRC in the name
		std::unordered_map<uint32_t, Set> crc;  // per full-model CRC32
	};
	std::unordered_map<std::string, Entry> byName_;
	std::unordered_map<std::string, Entry> tree3d_;  // passthru_lod models: plain sets only
	size_t files_ = 0, tree3dFiles_ = 0;
	std::optional<std::string> findIn(const std::unordered_map<std::string, Entry>& map, const std::string& fullModel, int level, const vfs::AssetSource& assets) const;
	bool pickByFit_ = true;

	// File picked per (full model, slot) when a slot has several, and the boxes compared (each read once).
	struct FitMemo {
		std::mutex mutex;
		std::unordered_map<std::string, std::string> picked;  // full model | path-order file -> file
		std::unordered_map<std::string, std::optional<ModelBox>> boxes;  // F|full model, L|LOD model
		FitStats stats;
	};
	std::unique_ptr<FitMemo> fits_ = std::make_unique<FitMemo>();
	const std::string& choose(const std::string& fullModel, const Files& files, const vfs::AssetSource& assets) const;
	std::optional<ModelBox> box(const std::string& meshPath, bool lodModel, const vfs::AssetSource& assets) const;

	// CRC32 of every copy of a full model, winner first (computed once per path).
	struct CrcMemo {
		std::mutex mutex;
		std::unordered_map<std::string, std::vector<uint32_t>> byPath;
	};
	std::unique_ptr<CrcMemo> crcs_ = std::make_unique<CrcMemo>();
	const std::vector<uint32_t>& copyCrcs(const std::string& meshPath, const vfs::AssetSource& assets) const;
};

}
