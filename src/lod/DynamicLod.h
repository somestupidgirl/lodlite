#pragma once
// Dynamic, animated, and night-glow LOD classification and list writer.
//
// Static BTO chunks cannot animate (windmills, waterwheels, waterfalls, bobbing ships, fires) or
// change with quests/worldstate (Civil War, Hearthfire, enable parents, quest aliases/scripts).
// This module selects those references and writes `lodlite\<world>.dynamic`, which the runtime SKSE
// plugin (`runtime/src/lod/DynamicLod`) clones and manages under TES::objRoot. Any always-present
// reference promoted to dynamic (e.g. a spinning windmill) is returned in `staticExclusions` so the
// static chunk and mid-ring omit it (never drawing a frozen copy over an animated one). Night-glow
// window overlays (*glow_lod*.nif) layer on top of static buildings and do NOT exclude them.

#include "LodModels.h"
#include "Nif.h"
#include "ObjectChunk.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::lod {

inline constexpr std::string_view kDynamicListHeader = "lodlite dynamic 1";

// Bitmask stored in `lodlite\<world>.dynamic` and read by `runtime/src/lod/DynamicLod.cpp`.
namespace DynamicFlag {
	inline constexpr uint32_t Switchable = 1u << 0;      // check live IsDisabled() of parent (or ref)
	inline constexpr uint32_t ParentOpposite = 1u << 1;  // invert parent's enable state
	inline constexpr uint32_t Animated = 1u << 2;        // start & update NiTimeControllers
	inline constexpr uint32_t NightGlow = 1u << 3;       // draw only during night hours
	inline constexpr uint32_t ChildWorld = 1u << 4;      // placed in a merged child world (city)
	inline constexpr uint32_t UseBaseSwaps = 1u << 5;    // apply MODS + STAT MATO from base (full model)
	inline constexpr uint32_t StartsDisabled = 1u << 6;  // fallback initial state if parent/ref unresolved
}

// Indexes dynamic / animated / glow LOD NIFs shipped by DynDOLOD Resources SE and mods
// (*_dyndolod_lod.nif, *glow_lod[_0-2].nif, and standalone meshes\dyndolod\lod\*.nif).
class DynamicModelIndex {
public:
	static DynamicModelIndex build(const vfs::AssetSource& assets);

	// Lightweight dynamic/animated LOD NIF for a full model (meshes-relative, no leading "meshes\").
	std::optional<std::string> findDynamicLod(const std::string& fullModel, const vfs::AssetSource& assets) const;
	// Companion night-glow window overlay NIF for a full model (meshes-relative, no leading "meshes\").
	std::optional<std::string> findGlowLod(const std::string& fullModel) const;
	// Cached NIF animation/effect/bounds inspection (thread-safe).
	nif::NifAnimationInfo inspect(const std::string& meshPath, const vfs::AssetSource& assets) const;

	size_t dynamicFiles() const { return dynamicFiles_; }
	size_t glowFiles() const { return glowFiles_; }

private:
	struct DynSet {
		std::string any;
		std::unordered_map<uint32_t, std::string> crc;
	};
	std::unordered_map<std::string, DynSet> dynamicByStem_;
	std::unordered_map<std::string, std::string> glowByStem_;  // stem (without "glow") -> best glow LOD path
	size_t dynamicFiles_ = 0;
	size_t glowFiles_ = 0;

	struct Cache {
		std::mutex mutex;
		std::unordered_map<std::string, nif::NifAnimationInfo> anim;
		std::unordered_map<std::string, std::vector<uint32_t>> crc;
	};
	std::unique_ptr<Cache> cache_ = std::make_unique<Cache>();

	const std::vector<uint32_t>& copyCrcs(const std::string& meshPath, const vfs::AssetSource& assets) const;
};

struct DynamicEntry {
	uint32_t refId = 0;
	uint32_t baseId = 0;
	uint32_t parentId = 0;  // persistent root enable parent (0 if none)
	uint32_t flags = 0;
	float maxDist = 40960.0f;
	std::string model;  // meshes-relative (no leading "meshes\"), what BSModelDB::Demand takes
	const world::Placement* ref = nullptr;
	bool lodModel = false;  // model is a dynamic / glow LOD model (not the full model): shape-name terms apply
};

struct DynamicStats {
	size_t total = 0;
	size_t switchable = 0;
	size_t animated = 0;
	size_t nightGlow = 0;
	size_t excludedFromStatic = 0;
	size_t unnamed = 0;
	size_t sphereNormalModels = 0;  // dynamic LOD models listed as their spherenormals copy
	bool written = false;
};

struct DynamicSelection {
	std::vector<DynamicEntry> entries;
	std::unordered_set<uint32_t> staticExclusions;  // alwaysPresent() refs promoted to dynamic (omit from BTO & MidRing)
	DynamicStats stats;
	const vfs::AssetSource* assets = nullptr;  // collectDynamicRefs': writeDynamicList reads the models it copies through it
};

DynamicSelection collectDynamicRefs(const world::WorldModel& model, const world::Worldspace& world,
	const std::vector<const world::Worldspace*>& merged, const LodModelIndex* lodModels,
	const DynamicModelIndex& dynamicModels, const vfs::AssetSource& assets);

// Data-relative path: `lodlite\<world>.dynamic`.
std::string dynamicListPath(std::string_view world);

// Writes `lodlite\<world>.dynamic` atomically (only when content changes).
// With sel.assets: a dynamic / glow LOD model with a shape named "spherenormals" (ShapeTokens) is listed
// as a copy whose normals point from the model's centre (sphereNormalsCentre; nif::withSphereNormals),
// meshes\lodlite\dynamic\<world>\<model>; copies no entry uses any more are deleted.
DynamicStats writeDynamicList(const std::filesystem::path& out, const world::WorldModel& model, std::string_view world,
	const DynamicSelection& sel, const RotationConvention& rotation);

// Also deletes the world's spherenormals copies.
bool removeDynamicList(const std::filesystem::path& out, std::string_view world);
// The list is there, and so is every copy it names.
bool dynamicListCurrent(const std::filesystem::path& out, std::string_view world);

}
