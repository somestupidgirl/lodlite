#pragma once
// Mid ring: full models of landmark references (city walls, mountains, big rocks) drawn past
// uGridsToLoad, in place of the engine's large references. The engine's version keeps the full
// models of a world's RNAM refs loaded out to uLargeRefLODGridSize and hides each cell's
// -LargeRef LOD once they are in; its rules (only refs whose winning record is in a master-flagged
// plugin stay large, zero list entries pending forever, ...) each cost a debugging session.
// lodlite keeps the idea and owns the rules: the CLI picks the refs and lists them with their
// transforms in lodlite\<world>.ring; their LOD goes into -LargeRef shapes; the SKSE plugin
// (runtime/src/lod/MidRing) empties the engine's lists, draws copies of the full models in the
// large-ref grid outside the loaded cells, and hides a cell's -LargeRef LOD once its copies are in.
// The full model comes from the base object as it is in game, so PGLite's meshes and SkyPatcher
// model edits apply.
#include "LargeRefMode.h"
#include "ObjectChunk.h"
#include "world/Model.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_set>

namespace lodlite::lod {

// The refs of the world itself (child worlds stay plain LOD for now) that every plugin's RNAM lists,
// whatever plugin holds the winning record, always present, with a model.
std::unordered_set<uint32_t> ringRefs(const world::WorldModel& model, const world::Worldspace& world,
	const std::unordered_set<uint32_t>* exclude = nullptr);

// The refs whose LOD goes into -LargeRef shapes under this mode.
const std::unordered_set<uint32_t>& largeRefSet(LargeRefMode mode, const world::Worldspace& world, const std::unordered_set<uint32_t>& ring);

// Data-relative path of a world's ring list, which the SKSE plugin reads. First line
// kRingListHeader, then one line per ref, sorted by cell and FormKey, tab-separated:
// ref plugin, ref local ID (hex), base plugin, base local ID (hex), cell x, cell y, then
// "px py pz m00 m01 m02 m10 m11 m12 m20 m21 m22 scale" (world = m * (scale * v) + p, m row-major).
std::string ringListPath(std::string_view worldEditorId);
inline constexpr std::string_view kRingListHeader = "lodlite ring 1";  // runtime/src/lod/MidRing.cpp checks it

struct RingList {
	size_t refs = 0, cells = 0;
	size_t unnamed = 0;    // refs left out: their plugin has no name in the load order
	bool written = false;  // false: the file on disk already had these lines
};
// listName: the name the list goes by, the world's editor ID when empty (a season's: "Tamriel.WIN").
RingList writeRingList(const std::filesystem::path& out, const world::WorldModel& model, const world::Worldspace& world,
	const std::unordered_set<uint32_t>& refs, const RotationConvention& rotation, std::string_view listName = {});
// Engine mode: no list. True when one was there.
bool removeRingList(const std::filesystem::path& out, std::string_view worldEditorId);
// The whole-build check: the list is there exactly in ring mode.
bool ringListCurrent(const std::filesystem::path& out, std::string_view worldEditorId, LargeRefMode mode);

}
