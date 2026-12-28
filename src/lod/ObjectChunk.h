#pragma once
// Object LOD for one chunk (level x level cells), built from the world model and
// the LOD models mods ship. Output is engine-format shapes (nif::LodShape).
#include "AutoLod.h"
#include "LodMaterials.h"
#include "LodModels.h"
#include "ObjectAtlas.h"
#include "Nif.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"
#include "world/Terrain.h"

#include <array>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <tuple>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace lodlite::lod {

// How REFR DATA rotation (radians) becomes a matrix: product of axis rotations
// in 'order' (0 x, 1 y, 2 z), each by sign * angle. Settled against the oracle.
struct RotationConvention {
	std::array<int, 3> order{0, 1, 2};
	float sign = -1.0f;
	std::string name() const;
	static std::vector<RotationConvention> all();
};

using Mat3 = std::array<std::array<float, 3>, 3>;
Mat3 rotationMatrix(const std::array<float, 3>& angles, const RotationConvention& rc);

// Parsed LOD models, shared by chunk builds on several threads.
class MeshCache {
public:
	// materials: dresses LOD models like their full models (dressed()); null keeps them as shipped.
	// autoLod: serves generated models (autoLodPath) from the full models; null: those paths are missing.
	explicit MeshCache(const vfs::AssetSource& assets, FullModelMaterials* materials = nullptr, const AutoLodConfig* autoLod = nullptr) :
		assets_(assets), materials_(materials), autoLod_(autoLod) {}
	// LOD model path as stored in MNAM (relative to meshes\\), or a generated model's autoLodPath;
	// nullptr when missing or unreadable.
	const std::vector<nif::Mesh>* get(const std::string& path);
	// The LOD model as it stands in for this full model with these alternate textures
	// (FullModelMaterials::dress); get() when no materials were given.
	const std::vector<nif::Mesh>* dressed(const std::string& path, const std::string& fullModel, std::span<const TextureSwap> swaps = {});
	// Bounds diagonal of a LOD model in model units; 0 when missing.
	float size(const std::string& path);
	// Distance from a LOD model's origin to the farthest corner of its bounding box, in model units:
	// an upper bound of its reach around the ref's position at any rotation; 0 when missing.
	float reach(const std::string& path);
	// Axis-aligned bounds {lo, hi} of a LOD model in model units; all 0 when missing.
	std::pair<std::array<float, 3>, std::array<float, 3>> boundsOf(const std::string& path);
	// LOD models that lost ground-blend skirts (dropGroundBlend), with the shapes dropped from each.
	std::map<std::string, size_t> groundBlendModels() const;
	// True when the DDS at Data-relative 'path' is in a format Skyrim SE can load directly (or is
	// lodlite's own generated texture / absent, which is handled separately). Memoized per path.
	bool isLoadableTexture(const std::string& path);
	// True when the DDS at Data-relative 'path' exists, is Skyrim-loadable, and exceeds maxSize
	// on either dimension (needs a mip-sliced tiling LOD copy). Memoized per path.
	bool needsTilingCap(const std::string& path, uint32_t maxSize = kMaxTilingLodTextureSize);
	// True when the DDS at Data-relative 'path' carries pixels with alpha < 240 (needs an opaque
	// alpha=255 copy when used on a non-atlased opaque LOD shape). Memoized per path.
	bool hasLowAlpha(const std::string& path);
	// Counts of solid dressed shapes whose diffuse texture is valid vs missing/unloadable.
	struct TextureHealth {
		size_t valid = 0, missing = 0;
	};
	TextureHealth textureHealth(const std::string& path, const std::string& fullModel, std::span<const TextureSwap> swaps = {});
	// True when any shape of the dressed model names a diffuse texture that is missing from VFS or
	// unloadable (used to reject broken shipped _lod meshes that expect TexGen output).
	bool hasMissingDiffuse(const std::string& path, const std::string& fullModel, std::span<const TextureSwap> swaps = {});

private:
	const vfs::AssetSource& assets_;
	FullModelMaterials* materials_ = nullptr;
	const AutoLodConfig* autoLod_ = nullptr;
	// Records what dropGroundBlend took from a model (key: meshKey), from its file or a dressed copy.
	void dropGroundBlend(std::vector<nif::Mesh>& meshes, const std::string& key, bool dressed);

	mutable std::mutex mutex_;
	std::map<std::string, std::optional<std::vector<nif::Mesh>>> cache_;  // node-based: entries never move
	std::map<std::tuple<std::string, std::string, uint64_t>, std::vector<nif::Mesh>> dressed_;  // (LOD, full, swap list hash) -> dressed
	struct Bounds {
		std::array<float, 3> lo{}, hi{};  // all 0 for a missing or empty model
	};
	Bounds bounds(const std::string& path);
	std::map<std::string, Bounds> bounds_;
	// Skirt shapes dropped per model: from the file, and the most any dressed copy lost on top
	// (dressing can give a shape the full model's skirt texture). Kept apart so the report does not
	// depend on the order threads dress copies in.
	struct SkirtCount {
		size_t file = 0, dressedMax = 0;
	};
	std::map<std::string, SkirtCount> groundBlend_;
	struct DdsInfo {
		bool loadable = true;
		uint32_t width = 0, height = 0;
	};
	DdsInfo ddsInfo(const std::string& path);
	std::unordered_map<std::string, DdsInfo> ddsInfo_;
	std::unordered_map<std::string, bool> lowAlpha_;
	std::map<std::tuple<std::string, std::string, uint64_t>, TextureHealth> health_;
};

// A reference placed in a chunk's cells: in the chunk's world or a merged child world.
struct ChunkRef {
	uint32_t id = 0;
	const world::Placement* ref = nullptr;
	const world::Worldspace* world = nullptr;
};

// DynDOLOD's CrownBrightness / TrunkBrightness / FlatTrunkBrightness: multiplied into the vertex
// colours (RGB, clamped to 0..1; a shape without colours counts as white) of the parts of tree LOD
// models (trees, and statics drawing a 3D tree LOD model) whose shape name contains "crown",
// "trunk" or "flattrunk", case-blind (a flattrunk part takes FlatTrunkBrightness only; hybrid models
// name their parts so). 1: unchanged.
struct TreeBrightness {
	float crown = 1, trunk = 1, flatTrunk = 1;
	bool any() const { return crown != 1 || trunk != 1 || flatTrunk != 1; }
	float of(std::string_view shapeName) const;  // 1 for a shape with none of the names
};

// DynDOLOD's shape-name terms ("Shape Names" on its 3D tree LOD model help): case-blind substrings
// of a LOD model's shape names, for any LOD model file in object LOD (generated models have none).
// crown / trunk / flattrunk are TreeBrightness'; donothing and scalexy ("not used") change nothing.
// A LOD model whose file name holds "passthru" (<tree>_<CRC32>passthru_lod.nif) is passthru in
// every shape.
//  passthru       keep the shape's shader: its flags (less those needing data a LOD shape lacks:
//                 skinning, env / parallax / facegen / landscape maps, refraction, multi-layer),
//                 slot 2 (glow / soft-light mask) and lighting effects; instead of lodlite's LOD flags
//  noatlas        own texture, never the atlas
//  usemipmaps     the texture's own mipmaps: lodlite paints atlas mips itself, so the part keeps its
//                 own texture (DynDOLOD puts the source mips in the atlas)
//  noreuv         UVs never moved by whole repeats to fit the atlas: outside 0..1, own texture
//  fixednormals   normals not rotated with the reference (world normals)
//  spherenormals  normals point away from the model's centre (bounds centre, at the model's base)
struct ShapeTokens {
	enum : uint8_t { PassThru = 1, NoAtlas = 2, UseMipmaps = 4, NoReuv = 8, FixedNormals = 16, SphereNormals = 32 };
	static uint8_t of(std::string_view shapeName);
	// PassThru when the file name holds "passthru": the bits every shape of the model has.
	static uint8_t ofModel(std::string_view lodModelPath);
};
// The point spherenormals normals point away from: XY centre of the bounds of all the model's parts,
// at their lowest Z (model space); 0,0,0 for a model with no vertices.
std::array<float, 3> sphereNormalsCentre(const std::vector<nif::Mesh>& parts);

// The terms in any shape of a LOD model, with ofModel's: 0 for none (and for a model that cannot be read).
uint8_t modelShapeTokens(const std::string& lodModelPath, MeshCache& meshes);

// The LOD model a base uses at one level: a file-name match for its model, else for a model
// an earlier plugin gave it (generators rename meshes, LOD models keep the original name),
// else its MNAM (statics). Path as found: file-name matches start with meshes\\, MNAM does not.
struct LodModelChoice {
	std::string path;
	const char* source = "";        // "file name", "file name (earlier model)", "MNAM", "generated" or "3D tree LOD"
	bool generated = false;         // path is an autoLodPath: simplified from the full model (AutoLod)
	bool brokenLodFallback = false; // AutoLod substituting for a shipped _lod with missing textures (bypass minSize)
};
std::optional<LodModelChoice> chooseLodModel(const world::BaseObject& base, int levelIdx, const LodModelIndex* lodModels, const vfs::AssetSource& assets);
std::vector<LodModelChoice> chooseLodModelCandidates(const world::BaseObject& base, int levelIdx, const LodModelIndex* lodModels, const vfs::AssetSource& assets);

// Objects this large (LOD model bounds diagonal x ref scale, world units) are on the skyline at
// every distance (mountains, cliffs): they show the next finer level's model (LOD8 the LOD4
// model, LOD16 the LOD8 one), which costs little since there are few of them.
inline constexpr float kSkylineSize = 4096.0f;

// Natural rock clutter (full model under landscape\rocks\: loose rocks, small rock piles) smaller
// than this (LOD model bounds diagonal x ref scale) gets no object LOD: from LOD distance it is
// noise on the terrain and costs draw time. Man-made pieces of any size (road chunks, wall
// blocks) are kept: they join into shapes that read from far away.
inline constexpr float kMinClutterSize = 600.0f;
bool isRockClutter(const world::BaseObject& base);

// The LOD model a ref shows in a chunk of this level: chooseLodModel at the level, or one level
// finer for skyline objects; with autoLod, a model generated from the full model when no shipped
// one exists (refs below AutoLodConfig::minSize are dropped by classifyRef, not here, so the input
// hash needs no model read). The chunk builder and the chunk input hash both use it.
// tree3d (ultra tree LOD at this level): trees and tree statics take their 3D tree LOD model
// (LodModelIndex::findTree3d) before anything else, when every texture it names exists (hybrid
// models name TexGen's trunk billboards; without them the tree stays a billboard) and every diffuse
// it is dressed with can be loaded (MeshCache::textureHealth), and when the
// tree is at least tree3dMinHeight tall: the full model's height above its origin x scale, as
// billboards measure it (TreeLodRules::minHeight; the 3D model's when the full one cannot be read).
// A shorter tree falls through to the other rules, so it gets no tree LOD, like a short billboard.
std::optional<LodModelChoice> refLodModel(const world::BaseObject& base, float scale, int level, const LodModelIndex* lodModels,
	const vfs::AssetSource& assets, MeshCache& meshes, const AutoLodConfig* autoLod = nullptr, std::span<const TextureSwap> swaps = {},
	bool tree3d = false, float tree3dMinHeight = 0);

// A model's top: the highest Z of its parts in model space (nullopt when it cannot be read or is empty).
std::optional<float> modelTop(const std::string& meshPath, MeshCache& meshes);

// Every ref of a world and its merged child worlds, sorted by FormID.
struct ChildWorldLod;
std::vector<ChunkRef> worldRefs(const world::Worldspace* world, const std::vector<ChildWorldLod>& merged);

// World-space axis-aligned bounding box derived from a base object's OBND and a placement.
struct WorldBox {
	std::array<float, 3> lo{};
	std::array<float, 3> hi{};
	bool valid = false;

	float maxExtent() const
	{
		return valid ? std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]}) : 0.0f;
	}
};
WorldBox worldBounds(const world::BaseObject& base, const world::Placement& placement);
// Fraction of box a's volume covered by box b expanded by margin on each side (0..1).
float boxCoverage(const WorldBox& a, const WorldBox& b, float margin = 0.0f);
// Lowercase model basename without folder or extension.
std::string twinModelStem(std::string_view path);
// Strips one exterior/interior/city suffix (_ext/ext/_int/int/inner/outer/city) for twin matching.
std::string normTwinStem(std::string_view stem);
// Shortest yaw difference in degrees [0, 180].
float yawDiffDeg(float aRad, float bRad);
// True for editor/CK marker meshes that never represent visible geometry.
bool isTwinMarkerModel(std::string_view path);
// True for flat landscape road meshes (landscape\roads\*): walled-city child worldspaces only
// place these outside the city walls as exterior backdrop copies, never as visible city skyline.
bool isChildRoadModel(std::string_view path);
// True when a child-world ref's full model (MODL) is already a LOD proxy (lod\* or *LOD.nif):
// city worldspaces only place these outside the walls as cheap interior-only exterior backdrops
// (e.g. Capital Whiterun Expansion's 0WRIntLodStables / 0WRIntLodGateTar / 0WRIntLodDrawBridge),
// never as real interior city architecture to project back into Tamriel.
bool isChildLodProxyModel(std::string_view path);

// Child-world refs that repeat a parent-world ref: cities place their gates, walls, and backdrop
// rocks in both worlds; LOD and stand-ins draw them once.
//   strict = true  (childWorldLod): exact model path within 8 u of an always-present parent ref
//                  (keeps kParentCopyShare city-discovery counts stable).
//   strict = false (classifyRef / DynamicLod): also catches disabled/deleted parent exact-stem
//                  twins within 32 u, displaced same/ext-int-inner-outer-city twins with >=50%
//                  3D OBND overlap, and same-origin symmetric (>=70%) or composite-*lod twins.
class ParentTwins {
public:
	ParentTwins(const world::WorldModel& model, const world::Worldspace* parent, const std::vector<ChunkRef>& refs, bool strict = false);
	ParentTwins(const world::WorldModel& model, const world::Worldspace* parent);
	bool contains(const world::Placement* childRef) const;

private:
	struct Entry {
		std::array<float, 3> pos{};
		float rotZ = 0.0f;
		std::string stem;
		std::string normStem;
		WorldBox box;
		float maxExtent = 0.0f;
		bool alwaysPresent = false;
		bool hasLod = false;
	};
	void addParentRef(const world::Placement* r);
	void addParentReplacedRef(const world::ReplacedRef& rr);
	std::string modelOf(const world::Placement* p) const;
	const world::WorldModel& model_;
	bool strict_ = false;
	std::unordered_multimap<std::string, const world::Placement*> parentByModel_;
	std::unordered_map<uint64_t, std::vector<Entry>> grid_;
};

// Base types whose references can carry object LOD (file-name matches work for all of them;
// only STAT has MNAM).
bool objectLodCandidate(world::BaseKind kind);

// A child worldspace with PNAM "use LOD data" is either a city the parent only shows from outside
// (WhiterunWorld: its buildings exist nowhere else) or a copy of the parent's area with its own
// set dressing (WhiterunDragonsreachWorld, the Great Porch: most refs repeat the parent's, plus
// backdrop props placed only for views from inside, such as a 1.3x tower top beside the real one).
// The parent's LOD takes the first kind only: a child whose object-LOD refs mostly twin parent refs
// (same model within 8 units) is a parent copy. Measured shares: the cities 1-5% (Riften 4.7%),
// WindhelmPitWorldspace 13%, WhiterunDragonsreachWorld 31%.
inline constexpr double kParentCopyShare = 0.1;
struct ChildWorldLod {
	const world::Worldspace* world = nullptr;
	size_t candidates = 0;       // always-present refs with an object-LOD base kind and a model
	size_t twins = 0;            // of those, refs that repeat a parent ref
	size_t droppedOutliers = 0;  // always-present object-LOD refs outside the city's connected cells (or at exact origin)
	std::unordered_set<uint64_t> cells;  // packed cell keys reachable (8-connected) from twin cells
	bool merged = false;         // shown through the parent's LOD

	bool includes(const world::Placement& r) const;
};
std::vector<ChildWorldLod> childWorldLod(const world::WorldModel& model, uint32_t worldId);
// The merged children of childWorldLod (with their connected city-cell footprints).
std::vector<ChildWorldLod> mergedChildren(const world::WorldModel& model, uint32_t worldId);

struct ChunkRequest {
	const world::WorldModel* model = nullptr;
	const world::Worldspace* world = nullptr;
	// Child worldspaces shown through this world's LOD (world::kParentUseLod). Their refs are
	// added unless outside the city's connected cells or duplicating a parent ref.
	std::vector<ChildWorldLod> merged;
	const LodModelIndex* lodModels = nullptr;  // file-name matches; preferred over MNAM
	const vfs::AssetSource* assets = nullptr;    // for CRC checks of full models and missing textures (ChunkStats)
	int level = 4, x = 0, y = 0;
	RotationConvention rotation;
	// The chunk's refs in a stable order (buildWorldLod: by FormKey, unchanged by load order moves). Null: collected from world and merged (slow for a
	// whole world: every chunk walks every ref).
	const std::vector<ChunkRef>* refs = nullptr;
	// Triangles of the chunk world's refs this far under the terrain or the water surface are
	// dropped (they are never seen and cost draw time). Null: no clipping. Merged child worlds are never clipped: their
	// own ground can differ from the parent's.
	const world::Terrain* terrain = nullptr;
	// Snow / ash materials (LodCover.h): their refs go into objsnow / objash shapes. Null: none.
	const class CoverIndex* covers = nullptr;
	// Parts whose UVs stay inside one texture repeat draw from this atlas's pages, one shape per
	// page and kind. Null: every part keeps its own texture.
	const ObjectAtlas* atlas = nullptr;
	// Refs of this world drawn in -LargeRef shapes (MidRing.h: the mid ring, or the engine's
	// large refs). Null: the world's engine large refs.
	const std::unordered_set<uint32_t>* largeRefs = nullptr;
	// Objects with no shipped LOD model get one simplified from their full model (AutoLod). Null: none.
	// The MeshCache given to the builder must have the same config.
	const AutoLodConfig* autoLod = nullptr;
	// Always-present refs promoted to runtime dynamic LOD (animated windmills, waterfalls, ships, fires):
	// omitted from static BTO chunks so no frozen copy draws under the animated runtime clone.
	const std::unordered_set<uint32_t>* dynamicRefs = nullptr;
	// Ultra tree LOD at this chunk's level: trees with a 3D tree LOD model draw it instead of a
	// billboard (refLodModel tree3d).
	bool ultraTrees = false;
	float tree3dMinHeight = 300;  // TreeLodRules::minHeight for those 3D trees (refLodModel)
	// Vertex colour factors for the crown / trunk parts of tree LOD models.
	TreeBrightness treeBrightness;
	// Non-atlased tiling source textures (lower textures\...) whose <= 512px copies exist at
	// tilingLodTexturePath(src). Null: shapes keep their original texture paths.
	const std::unordered_set<std::string>* tilingTextures = nullptr;
	// Non-atlased opaque diffuse source textures (lower textures\...) whose alpha=255 <= 512px
	// copies exist at opaqueTilingLodTexturePath(src). Null: shapes keep their original paths.
	const std::unordered_set<std::string>* opaqueTilingTextures = nullptr;
	// Optional world-wide ParentTwins built once over parent->refs (avoids chunk-border twin splits
	// and avoids rebuilding the spatial index per chunk). Null: built from refs.
	const ParentTwins* twins = nullptr;
	// Generated lodlite texture paths (lower textures\lodlite\pbr\... and textures\lodlite\texgen\...)
	// verified present on disk after texture generation; shapes naming a failed generated path fall
	// back to their loadable source or are skipped instead of emitting purple geometry.
	const std::unordered_set<std::string>* generatedTextures = nullptr;
};

// How deep a triangle must be, everywhere, to be clipped. Under the ground: just the gap between
// our bilinear heights and the engine's terrain triangles. Buried geometry is hidden near the
// player, so drawing it far away only lets it poke through the coarser LOD terrain (a pop), and
// clipping it cannot open a hole: the terrain is drawn there. Under water: deeper, since
// shallow water is seen into.
inline constexpr float kGroundClipDepth = 16.0f;
inline constexpr float kWaterClipDepth = 128.0f;

// What happened to one reference in the chunk (for the build report).
struct RefOutcome {
	enum class Kind : uint8_t { Built, NoLodModel, MissingModel, Tree, Disabled, Switchable, FullLod, Dynamic, Deleted, Duplicate, SmallClutter };
	uint32_t id = 0;
	const world::Placement* ref = nullptr;
	const world::BaseObject* base = nullptr;  // null for Deleted refs whose base is not a static
	const world::Worldspace* world = nullptr;  // where the ref is placed (the chunk's or a merged child)
	Kind kind{};
	bool large = false;
	struct Span {
		uint32_t shape, first, count;  // vertices this ref put in an output shape
	};
	std::vector<Span> spans;
	std::string model;  // LOD model used or missing
	const char* source = "";  // LodModelChoice::source
};

// A RefOutcome kind as reports print it.
const char* outcomeName(RefOutcome::Kind k);

// A tree reference with no LOD model, placed in world units; the tree LOD builder
// (TreeBillboards) turns these into geometry.
struct TreeInstance {
	std::string model;  // full model, relative to the meshes folder
	std::array<float, 3> pos;
	Mat3 rot;
	float scale = 1;
	bool large = false;
	uint8_t segment = 0;  // see chunkSegment
	size_t outcome = 0;   // index in ChunkStats::outcomes
};

struct ChunkStats {
	size_t refs = 0, largeRefs = 0, shapes = 0, vertices = 0, triangles = 0;
	size_t clippedTriangles = 0;  // under the terrain or the water (ChunkRequest::terrain)
	std::vector<TreeInstance> trees;
	std::vector<RefOutcome> outcomes;  // statics and trees in the chunk, by FormID
	std::map<std::string, size_t> missingModels;  // path -> refs using it
	std::map<std::string, size_t> missingTextures;  // textures\... no mod or archive has -> shapes naming it (atlas shapes aside: the atlas reports a missing diffuse and paints a missing normal flat)
	size_t flatNormalShapes = 0;                    // shapes whose parts name no normal map: they get kFlatNormalTexture
	std::set<uint32_t> atlasSlots;                 // ObjectAtlas slots the shapes use
};

// South-west corner of the chunk whose first cell is (x, y), in world units.
std::array<float, 3> chunkCorner(int x, int y);

// LOD level index (0 for level 4, 1 for 8, 2 for 16, 3 for 32): MNAM slot, _lod_N.
int lodLevelIndex(int level);
// Shape scale of a chunk at this level (vertices are stored divided by it).
float chunkScale(int level);

// Segments per shape: one per cell at level 4 (the engine hides a cell's segment once the
// cell is loaded), a single one at the coarser levels.
uint32_t chunkSegmentCount(int level);
// Shape names the chunk builder gives (coverShapeName, objpassthru, treepassthru); the writer
// appends -LargeRef to shapes in the large-ref ring.
inline constexpr std::array<std::string_view, 5> kObjectLodShapeNames{"obj", "objsnow", "objash", "objpassthru", "treepassthru"};

// <world>.<level>.<x>.<y>.bto, the object chunk file name (any case). Seasonal files
// (<world>.<level>.<x>.<y>.<season>.bto, Seasons of Skyrim) do not parse.
struct ChunkName {
	std::string world;
	int level = 0, x = 0, y = 0;
};
std::optional<ChunkName> parseChunkFileName(std::string_view fileName);
// A world's chunk files (any level) in an objects folder (meshes\terrain\<world>\objects), in no
// particular order; none when the folder is missing.
std::vector<std::pair<ChunkName, std::filesystem::path>> objectChunkFiles(const std::filesystem::path& dir, std::string_view world);
// season (Seasons of Skyrim's WIN, SPR, SUM, AUT): <world>.<level>.<x>.<y>.<season>.bto.
std::string chunkFileName(std::string_view world, int level, int x, int y, std::string_view season = {});
// What the engine expects of a written chunk, checked on its parsed structure: root NiNode "obj",
// BSSubIndexTriShape under BSMultiBoundNode, known names, -LargeRef with its DOLRED data, scale and
// translation of the chunk, chunkSegmentCount segments covering every triangle in order. One line
// per problem; none for a good chunk.
std::vector<std::string> checkObjectLodChunk(const nif::ObjectLodInfo& info, const ChunkName& chunk);

// Segment of a reference in its cell: (cellX - x) * 4 + (cellY - y) at level 4, else 0.
uint8_t chunkSegment(const ChunkRequest& req, const std::array<int, 2>& cell);

// What static LOD does with one ref at req.level: built (model readable), or why not. nullopt
// for base types that never carry object LOD. The chunk builder, audit and oracle diff share it.
std::optional<RefOutcome> classifyRef(const ChunkRequest& req, const ChunkRef& ref, const ParentTwins& twins, MeshCache& meshes);

// Shapes in world units, grouped by texture set, alpha test and large-ref status.
std::vector<nif::LodShape> buildObjectChunk(const ChunkRequest& req, MeshCache& meshes, ChunkStats* stats = nullptr);

// Maps a non-atlased opaque shape's diffuse path (textures\lodlite\pbr\... or raw textures\...)
// to the VFS source texture path to inspect for low alpha; empty for TexGen/atlas/other generated paths.
std::string opaqueTilingSourceOf(std::string_view diffPath);
// Non-zero fingerprint when any non-atlased opaque shape of 'parts' needs an opaque tiling copy
// (used by chunk hashes to rebuild only chunks affected by low-alpha opaque tiling diffuses).
// termsModel: the LOD model file whose shape-name terms (ShapeTokens) decide what stays out of the
// atlas; empty for a generated model (it has none).
uint64_t opaqueTilingModelKey(const std::vector<nif::Mesh>& parts, bool atlasEnabled, const vfs::AssetSource& assets, MeshCache& meshes,
	std::string_view termsModel = {});

// What a chunk needs before it is built. Ignores req.atlas. Dresses the chunk's LOD models as the
// build does.
struct ChunkPlan {
	std::set<AtlasKey> atlasKeys;      // texture sets buildObjectChunk would take from an atlas (parts inside one texture repeat)
	std::set<std::string> textures;    // generated textures (textures\lodlite\..., lower case) its dressed models point at, clipped parts too
	std::set<std::string> tilingSources;  // non-atlased source textures (lower textures\...) exceeding kMaxTilingLodTextureSize
	std::set<std::string> opaqueTilingSources;  // non-atlased opaque diffuse sources (lower textures\...) with low/zero alpha
};
ChunkPlan planChunk(const ChunkRequest& req, MeshCache& meshes, bool planAtlas = true);

}
