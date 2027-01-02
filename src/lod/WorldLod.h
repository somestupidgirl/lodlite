#pragma once
// Object LOD for a whole worldspace: every chunk of the requested levels, rebuilt only when
// its inputs change. Each chunk's inputs (its references, their base objects, the LOD model
// files they resolve to, tree impostors and the atlas layout) are hashed; a manifest next to
// the output keeps the hashes of the last build. This is the call the SKSE plugin makes at
// game start; the CLI runs it offline against an MO2 instance.
#include "AutoLod.h"
#include "DynamicLod.h"
#include "LodCover.h"
#include "LodMaterials.h"
#include "LodModels.h"
#include "LodSettings.h"
#include "LodTextureBaker.h"
#include "MidRing.h"
#include "OcclusionFile.h"
#include "PbrPatcher.h"
#include "ObjectChunk.h"
#include "Seasons.h"
#include "TreeBillboards.h"
#include "TreeImpostors.h"
#include "vfs/TrackingAssetSource.h"

#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>

namespace lodlite::render {
class Gpu;
}

namespace lodlite::lod {

struct TerrainLodConfig;

struct WorldLodConfig {
	AutoLodConfig autoLod;  // generated LOD models for objects that have none
	std::vector<int> levels{4, 8, 16};
	std::vector<int> pruneLevels;  // levels whose old chunks/manifest lines are deleted when not in `levels`
	TreeLodRules treeRules;
	unsigned threads = 0;  // 0: one per hardware thread
	RotationConvention rotation;
	ObjectAtlasConfig atlas;
	LargeRefMode largeRefs = LargeRefMode::Ring;  // what -LargeRef shapes hold (MidRing)
	bool lodPickFit = true;  // LodModelIndex::build(pickByFit): in the shared key, so a switch re-checks every chunk
	bool bakeLodTextures = true;  // 3D high-to-low UV bake un-ruled shipped LOD sheets from active full models
};

// Per-world caches reused across Default and seasonal passes (WIN/SPR/SUM/AUT) of the same
// worldspace. All entries are season-invariant functions of the world's TrackingAssetSource.
struct WorldSeasonShare {
	FullModelMaterials materials;
	MeshCache meshes;
	CoverIndex covers;
	std::mutex stampMutex;
	std::unordered_map<std::string, uint64_t> stamps;
	std::unordered_map<std::string, uint64_t> dressInputs;
	std::map<std::tuple<std::string, std::string, uint64_t>, uint64_t> opaqueTilingKeys;

	WorldSeasonShare(const world::WorldModel& model, const vfs::AssetSource& assets,
		const TexGenRules* texGen, const PbrPatcher* pbr, const AutoLodConfig* autoLod, bool bakeLodTextures = true) :
		materials(assets, texGen, pbr, bakeLodTextures), meshes(assets, &materials, autoLod), covers(model, meshes) {}
};

struct WorldLodInputs {
	const world::WorldModel* model = nullptr;
	uint32_t worldId = 0;
	const LodModelIndex* lodModels = nullptr;
	const vfs::AssetSource* assets = nullptr;
	TreeImpostorCache* impostors = nullptr;  // null: no tree billboards
	render::Gpu* gpu = nullptr;              // atlas compression (null: CPU)
	std::filesystem::path out;               // Data-relative files go below it: a mod folder, or the runtime cache
	bool standIns = true;                    // level-4 stand-in models for merged child worlds (StandIns)
	const world::Terrain* terrain = nullptr;  // clips object triangles under the ground (null: none)
	const TexGenRules* texGen = nullptr;      // LOD textures stitched from current textures (null: LOD models' own)
	const PbrPatcher* pbr = nullptr;          // PGLite's TruePBR rules on full models (null: PGLite not active)
	std::optional<PbrLodTone> pbrTone;        // pre-detected CS PBR tone (avoids tracking SettingsUser.json in world deps)
	const DynamicModelIndex* dynamicModels = nullptr;  // dynamic / animated / night-glow LOD index (null: disabled)
	LodSettings settings;                     // chunk grid origin and extent (LODSettings\\<world>.lod; default: cell 0,0, unbounded)
	SeasonId season = SeasonId::Default;      // Default or WIN/SPR/SUM/AUT
	const WinterSnowContext* winterSnow = nullptr;     // Winter dynamic snow shader overlay (null outside Winter)
	std::vector<SeasonId> activeSeasons;               // active seasons for this world (so ObjectAtlas preserves sibling slots)
	const std::map<std::string, float>* defaultTreeScale = nullptr;  // Default pass treeScale: if identical, reuse Default's tree atlas
	bool buildOcclusion = true;                        // TVDT occlusion is season-invariant: built only on Default pass
	WorldSeasonShare* seasonShare = nullptr;           // optional shared per-world caches reused across seasons
	BakedPairIndex* bakedPairs = nullptr;              // optional shared (LOD, full) pair index reused across worlds
	const vfs::AssetSource* rawAssets = nullptr;       // optional untracked AssetSource for cross-world baked index/checks
};

struct LevelStats {
	size_t chunks = 0;     // chunks with candidate refs
	size_t built = 0;      // inputs changed (or first build): written
	size_t copied = 0;     // seasonal chunks identical to Default: fast-copied
	size_t unchanged = 0;  // same inputs as the last build: skipped
	size_t empty = 0;      // nothing to draw: no file
	size_t removed = 0;    // files of chunks that no longer exist or became empty
	size_t refs = 0, trees = 0, vertices = 0, triangles = 0;  // of the chunks built in this run
	size_t clippedTriangles = 0;  // under the terrain, in the chunks built in this run
};

struct WorldLodStats {
	std::map<int, LevelStats> levels;
	size_t treeModels = 0, atlasModels = 0;
	uint32_t atlasPages = 0, atlasWidth = 0, atlasHeight = 0;
	bool atlasWritten = false;
	std::map<std::string, size_t> missingModels;  // LOD model files that could not be read -> refs
	std::map<std::string, size_t> missingTextures;  // textures no mod or archive has -> parts naming them (ChunkStats)
	size_t flatNormalShapes = 0;                    // shapes given kFlatNormalTexture
	size_t standInCells = 0;                      // stand-in models written in this run (StandIns)
	size_t standInListCells = 0;                  // cells in lodlite\<world>.standins
	bool standInListWritten = false;
	bool standInPluginRemoved = false;            // lodlite.esp of a build before 2026-11-18 deleted
	RingList ring;                                // lodlite\<world>.ring (MidRing; ring mode)
	bool ringListRemoved = false;                 // engine mode: a ring list of an earlier build deleted
	DynamicStats dynamic;                         // lodlite\<world>.dynamic (DynamicLod)
	OcclusionFileStats occlusion;                 // lodlite\<world>.tvdt (OcclusionFile)
	PbrLodTextureStats pbrTextures;               // LOD copies of PBR albedo (LodMaterials)
	TexGenTextureStats texGenTextures;            // stitched LOD textures (TexGenTextures)
	BakedLodTextureStats bakedTextures;           // 3D high-to-low UV baked LOD texture sheets (LodTextureBaker)
	TilingLodTextureStats tilingTextures;         // mip-sliced <= 512px tiling LOD textures (LodMaterials)
	TilingLodTextureStats opaqueTilingTextures;   // alpha=255 <= 512px copies of low-alpha opaque tiling diffuses (LodMaterials)
	ObjectAtlasStats objectAtlas;                 // object LOD atlas (ObjectAtlas)
	std::map<std::string, float> treeScale;       // tree model -> max scale (for seasonal tree-atlas reuse check)
	unsigned threads = 0;
	double collectSeconds = 0, treeSeconds = 0, chunkSeconds = 0, textureSeconds = 0, atlasSeconds = 0, totalSeconds = 0;
};

// Data-relative locations of the outputs.
std::string objectChunkPath(std::string_view worldEditorId, int level, int x, int y, SeasonId season = SeasonId::Default);
std::string treeAtlasPath(std::string_view worldEditorId, uint32_t page = 0, SeasonId season = SeasonId::Default);
std::string manifestPath(std::string_view worldEditorId, SeasonId season = SeasonId::Default);
// meshes\terrain\<world>\trees\<World>[.<SUF>].lst: the engine's tree-LOD type list (.btt tree LOD).
// Tree LOD lives in the object chunks, so buildWorldLod writes an empty list (count 0)
// to switch the vanilla tree LOD off.
std::string treeListPath(std::string_view worldEditorId, SeasonId season = SeasonId::Default);

WorldLodStats buildWorldLod(const WorldLodInputs& in, const WorldLodConfig& cfg, const std::function<void(const std::string&)>& log = {});

// --- Whole-build check, before anything is parsed. Per-chunk hashes need the world model
// (seconds to build); this key is taken from file listings alone, so a start with nothing
// changed costs about a second. The caller marks a build complete (markWorldLodCurrent) after
// its last output; buildWorldLod clears the mark when it starts, so an interrupted build is
// never taken as current.

// What the caller's WorldLodInputs choose.
struct WorldLodChoices {
	const TreeBakeConfig* trees = nullptr;  // null: no tree billboards
	bool clip = true;                       // terrain given (triangles under ground and water clipped)
	const TexGenRules* texGen = nullptr;
	bool standIns = true;
	const PbrPatcher* pbr = nullptr;
	const TerrainLodConfig* terrain = nullptr;  // null: no terrain LOD (TerrainLod)
	std::optional<uint64_t> bosKey;             // precomputed content-hashed BOS key (nullopt: compute on demand)
	std::optional<uint64_t> pluginsKey;         // precomputed LOD-relevant plugin key (nullopt: raw plugin stamps)
	std::optional<uint64_t> seasonsKey;         // precomputed content-hashed Seasons key (nullopt: 0)
};
// The plugins (name and stamp, load order; generated LOD plugins left out), LOD discovery
// assets (archives, dyndolod\, lodsettings\, loose LOD NIFs/DDSs), BOS content hash, config
// and choices; paired with per-world recorded asset dependencies (lodlite\<world>.deps).
// Split in two so a run over many worlds computes the shared part once, then per world.
// Sub-hashes that compose worldLodSharedKey, stored alongside the combined key in
// lodlite\<world>.inputs so logs can report which input group triggered a recheck.
struct WorldLodKeyParts {
	uint64_t version = 0;
	uint64_t plugins = 0;
	uint64_t assets = 0;
	uint64_t texGen = 0;
	uint64_t pbr = 0;
	uint64_t bos = 0;
	uint64_t terrain = 0;
	uint64_t options = 0;
	uint64_t seasons = 0;
};
WorldLodKeyParts worldLodSharedKeyParts(const vfs::AssetSource& assets, const std::vector<std::string>& plugins, const WorldLodConfig& cfg, const WorldLodChoices& choices);
uint64_t worldLodSharedKey(const WorldLodKeyParts& parts);
uint64_t worldLodSharedKey(const vfs::AssetSource& assets, const std::vector<std::string>& plugins, const WorldLodConfig& cfg, const WorldLodChoices& choices);
uint64_t worldLodInputsKey(uint64_t sharedKey, std::string_view worldEditorId);
// Checks shared global output textures once per run (flat normal, PBR albedo copies, stitched
// TexGen textures, tiling LOD textures); empty when all are present and current.
std::string sharedOutputsMissingReason(const std::filesystem::path& out, const vfs::AssetSource* assets, const PbrLodTone* pbrTone = nullptr);
// Optional precomputed context passed into worldLodRebuildReason so multi-world up-to-date
// checks avoid repeating global manifest/stat scans per world.
struct WorldRebuildCheck {
	const WorldLodKeyParts* parts = nullptr;
	const vfs::AssetSource* assets = nullptr;
	const PbrPatcher* pbr = nullptr;
	const std::vector<std::string>* bosChanged = nullptr;
	const std::vector<std::string>* pluginsChanged = nullptr;
	const std::vector<std::string>* seasonsChanged = nullptr;
	const std::string* sharedOutputsReason = nullptr;  // non-null: prechecked via sharedOutputsMissingReason()
};
// Empty when the last complete build had this key, its recorded asset dependencies still match
// (when assets is given), and its outputs are in place; otherwise a short human-readable reason.
std::string worldLodRebuildReason(const std::filesystem::path& out, std::string_view worldEditorId, uint64_t key, LargeRefMode largeRefs,
	const WorldRebuildCheck& check = {});
// The last complete build had this key and its outputs are in place: chunk files, atlas, PBR
// and stitched texture copies.
bool worldLodCurrent(const std::filesystem::path& out, std::string_view worldEditorId, uint64_t key, LargeRefMode largeRefs);
// activeSeasons, seasonsOutcome (lod::seasonsOutcome): null keeps what the record says.
void markWorldLodCurrent(const std::filesystem::path& out, std::string_view worldEditorId, uint64_t key, const WorldLodKeyParts* parts = nullptr,
	const std::vector<SeasonId>* activeSeasons = nullptr, std::optional<uint64_t> seasonsOutcome = std::nullopt);
// The Seasons part of a world's build record: its key (WorldLodKeyParts::seasons) and what the
// configs did to the world (absent in records of earlier versions).
struct SeasonsRecord {
	uint64_t key = 0;
	std::optional<uint64_t> outcome;
};
std::optional<SeasonsRecord> readSeasonsRecord(const std::filesystem::path& out, std::string_view worldEditorId);
void writeWorldLodDeps(const std::filesystem::path& out, std::string_view worldEditorId, const std::vector<vfs::AssetDep>& deps, bool mergeExisting = false,
	const PbrPatcher* pbr = nullptr, const vfs::AssetSource* assets = nullptr);
std::string inputsPath(std::string_view worldEditorId);  // lodlite\<world>.inputs
std::string depsPath(std::string_view worldEditorId);    // lodlite\<world>.deps

// Deletes every output of one seasonal pass (WIN/SPR/SUM/AUT) of a world. Returns files deleted.
size_t removeSeasonWorldLod(const std::filesystem::path& out, std::string_view worldEditorId, SeasonId season);
// Deletes every output of a world (chunks, tree list, atlas pages, ring and stand-in lists,
// manifest, plus all seasonal outputs) from the output folder. Returns files deleted.
size_t removeWorldLod(const std::filesystem::path& out, std::string_view worldEditorId);

// Deletes the generated textures (PBR albedo copies, stitched TexGen textures) no chunk of any
// world in the output points at any more, as the worlds' manifests list them. Run after the
// worlds are built: a chunk not yet rewritten still points at its old textures. Nothing is
// deleted while a manifest line does not list its textures (written before they were listed).
struct UnusedLodTextures {
	size_t pbr = 0, texGen = 0, baked = 0, tiling = 0, opaqueTiling = 0;
};
UnusedLodTextures removeUnusedLodTextures(const std::filesystem::path& out);

}
