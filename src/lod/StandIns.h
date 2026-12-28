#pragma once
// Stand-ins: object LOD that stays when its cell loads. Object LOD shows a merged child world
// (WhiterunWorld, Dragonsreach) from the parent (Tamriel), but once a parent cell loads the
// engine hides that cell's LOD and draws only the parent's own refs: what only the child world
// places leaves a hole near the city. For every level-4 cell, the child-world part of the
// chunk geometry (LOD models and tree billboards, the same triangles the chunk draws) becomes
// one static model. No plugin: the lodlite SKSE plugin attaches the model to the parent cell's
// 3D when that cell has loaded (runtime/src/lod/StandIns), so it shows exactly when the LOD it
// stands in for is hidden, and is rebuilt with the chunk. The cells that have one are listed in
// lodlite\<world>.standins.
#include "ObjectChunk.h"
#include "world/Model.h"

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace lodlite::lod {

// Child refs the parent already draws when the cell loads: vanilla "<model>LOD"/"<model>_LOD"
// stand-ins, nudged same/normalized-stem border twins, and same-origin OBND-covered twins.
class ParentLodStandIns {
public:
	ParentLodStandIns(const world::WorldModel& model, const world::Worldspace* parent);
	bool contains(const world::Placement& childRef, const world::BaseObject& base) const;

private:
	struct Entry {
		std::array<float, 3> pos{};
		float rotZ = 0.0f;
		std::string stem;
		std::string normStem;
		WorldBox box;
		float maxExtent = 0.0f;
		bool alwaysPresent = false;
	};
	std::unordered_map<uint64_t, std::vector<Entry>> grid_;
};

// The triangles of a built chunk that child-world refs put there (RefOutcome spans), with
// their segments.
std::vector<nif::LodShape> childWorldGeometry(const std::vector<nif::LodShape>& chunk, const ChunkStats& stats,
	const world::Worldspace* parent, const ParentLodStandIns& parentStandIns);
// The chunk's child-world trees (for billboards).
std::vector<TreeInstance> childWorldTrees(const ChunkStats& stats, const world::Worldspace* parent, const ParentLodStandIns& parentStandIns);

// Data-relative model path of a cell's stand-in, and the folder of a world's.
std::string standInModelPath(std::string_view worldEditorId, int cellX, int cellY);
std::string standInFolder(std::string_view worldEditorId);
// Cell centre at height 0: the model's origin and the ref's position.
std::array<float, 3> standInOrigin(int cellX, int cellY);

// Replaces the stand-ins of the 4x4 cells of a level-4 chunk with these shapes (split by
// segment); cells left without geometry lose their file. Returns the cells written.
size_t writeStandInModels(const std::filesystem::path& out, std::string_view worldEditorId, int chunkX, int chunkY,
	const std::vector<nif::LodShape>& shapes);
void removeStandInModels(const std::filesystem::path& out, std::string_view worldEditorId, int chunkX, int chunkY);

// Data-relative path of a world's stand-in list, which the SKSE plugin reads: the first line is
// kStandInListHeader, then one "x y" line per cell with a model on disk, sorted.
std::string standInListPath(std::string_view worldEditorId);
inline constexpr std::string_view kStandInListHeader = "lodlite standins 1";  // runtime/src/lod/StandIns.cpp checks it

struct StandInList {
	size_t cells = 0;
	bool written = false;  // false: the list on disk already had these lines
};
// Lists the stand-in models on disk; a world without any gets no list.
StandInList writeStandInList(const std::filesystem::path& out, std::string_view worldEditorId);
// The list is there whenever models are (the whole-build check).
bool standInListCurrent(const std::filesystem::path& out, std::string_view worldEditorId);
// Deletes lodlite.esp and lodlite\standins.ids: builds before 2026-11-18 placed the stand-ins
// with a plugin. True when the plugin was there.
bool removeStandInPlugin(const std::filesystem::path& out);

}
