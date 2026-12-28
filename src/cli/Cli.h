#pragma once
// lodlite_cli: the arguments, the helpers its commands share (opening the load order and files a
// command reads) and the commands, one file each; main.cpp picks one from the command line.
#include "LargeRefMode.h"
#include "util/Files.h"
#include "util/Time.h"
#include "vfs/Mo2Instance.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace lodlite::vfs {
class AssetSource;
}
namespace lodlite::lod {
struct TreeBakeConfig;
class TexGenRules;
class LodModelIndex;
}

namespace lodlite::cli {

namespace fs = std::filesystem;

struct Args {
	std::string command;
	fs::path instance;
	vfs::Mo2Overrides mo2;
	std::string profile, world = "Tamriel";
	fs::path compare;
	std::string target;  // nifdump: file path or Data-relative path
	std::string lod;     // audit: LOD model checked against --file
	int level = 4, x = 0, y = 0;
	int error = -1;           // terraintile: simplification error in world units (-1: the level's default, 0: the full grid)
	int sample = 0;           // occlusion: compute at most this many cells, evenly spread (0: all)
	std::string occlusion;    // occlusion: --occ key=value,... (lod::OcclusionSettings)
	fs::path clearances;      // occlusion: per computed cell and block, the clearance that would show it (tsv)
	bool layers = false;      // terraintile: summary of the LAND texture layers instead of the meshes
	bool textures = false;    // terraintile: bake the diffuse and normal textures instead of the meshes
	bool normalDetail = true; // terraintile --textures: landscape normal maps' detail on the slope (0: slope only)
	bool terrainLod = true;   // occlusion: cells without LAND take the installed terrain LOD's heights (0: their water)
	fs::path terrainLodSkip;  // occlusion: a folder those tiles are read without (another generator's terrain LOD)
	fs::path objects;         // occlusion: an output folder whose finest meshes\terrain\<world>\objects .bto give object LOD heights
	int views = 0, size = 0;  // bake: near leaf cards (0: the world build's), tree view size (0: the command's default)
	bool trees = true;        // chunk: tree billboards
	bool impostors = false;   // chunk: octahedral impostor trees instead of billboards (drawn by our CS fork only)
	std::vector<int> ultraTrees;  // world / chunk: levels whose trees draw their 3D tree LOD model (DynDOLOD ultra Level0; empty: billboards)
	float crownBrightness = 1, trunkBrightness = 1, flatTrunkBrightness = 1;  // world / chunk: tree LOD models' crown / trunk / flattrunk vertex colours (lod::TreeBrightness)
	fs::path out, report, png;
	fs::path cache;           // tree impostor cache (default: next to the exe)
	std::vector<int> levels{4, 8, 16};  // world
	bool hasLevels = false;             // --levels explicitly passed on the command line
	bool mapLod32 = false;              // world: also generate Object LOD 32 (.32.bto) for 3D map mods (off by default for FWMF)
	std::vector<std::string> excludeWorlds;  // world: lower-case editor IDs to skip (--exclude-worlds)
	unsigned threads = 0;               // world: 0 = all hardware threads
	fs::path ours;                      // lodcompare: our objects folder (default: lodlite - Output)
	int top = 12;                       // lodcompare: composites written for the worst chunks
	bool withTrees = false;             // lodcompare: include tree shapes; occlusion: tree billboards raise the samples too
	bool hasXY = false;                 // --x / --y given
	bool clip = true;                   // world: clip object triangles under the terrain (0: A/B baseline)
	bool atlas = true;                  // world: object LOD atlas (0: every LOD shape keeps its own texture)
	bool texGen = true;                 // world / chunk: stitch TexGen-rule LOD textures (0: LOD models' own textures)
	bool derive = false;                // rules: derive stitch rules from the shipped copies and compare them with TexGen's
	fs::path texGenRules;               // TexGen rule folder (default: found through MO2's registered TexGen / DynDOLOD)
	bool texGenProgram = true;          // world / chunk: the registered programs' rule folders (0: mods' Data\DynDOLOD\ rules only, as without DynDOLOD; --texgen-rules wins)
	bool texGenDerive = true;           // world / chunk: rules fitted from shipped LOD textures that have none (TexGenDerivedRules)
	bool terrainTiles = true;           // world: terrain LOD meshes and textures from LAND (lod/TerrainLod; 0: none, an earlier build's deleted)
	bool terrainVertexColors = true;    // world / terraintile --textures: bake LAND vertex colors (VCLR) into terrain LOD diffuse textures
	bool seasons = true;                // world: Seasons of Skyrim seasonal object and terrain LOD when its DLL is installed (lod/Seasons; 0: none, an earlier build's deleted)
	bool force = false;                 // world: build even when the inputs match the last complete build
	bool terrain = false;               // refs: each ref of the area with the terrain height under it
	bool autoLod = true;                // world / chunk: LOD models simplified from full models for objects that have none
	bool lodPickFit = true;             // world / chunk / audit / oracle...: several LOD model files for one name: the one whose box fits the full model best (0: last in path order)
	lod::LargeRefMode largeRefs = lod::LargeRefMode::Ring;  // world / chunk: what -LargeRef shapes hold (ring, or engine)
};

// The command (argv[1]) and its "--key value" pairs.
Args parse(int argc, char** argv);

// The load order and files a command reads (lod::openInputs: without lodlite's outputs).
// nifdump and files keep the game's view (Mo2Instance::open as it is).
vfs::Mo2Instance openInputs(const Args& a, const fs::path& alsoSkip = {});

// For a command that writes --out: marks it as lodlite output first, so it is not read back.
vfs::Mo2Instance openToWrite(const Args& a);

// Tree bake settings: --size is the largest view side (default 256).
lod::TreeBakeConfig treeBakeConfig(const Args& a, const vfs::AssetSource& assets);

// TexGen's rule folders: --texgen-rules, else Edit Scripts\DynDOLOD\Configs next to a TexGen or
// DynDOLOD program registered in MO2.
std::vector<fs::path> texGenRuleDirs(const Args& a, const vfs::Mo2Instance& mo2);

// TexGen's rules: --texgen-rules, else Edit Scripts\DynDOLOD\Configs next to a TexGen or DynDOLOD
// program registered in MO2 (none with --texgen-program 0); mods' own rule files (Data\DynDOLOD\) are
// read either way. --texgen-derive (default on) adds rules fitted from shipped LOD textures that have
// none (lod::deriveMissingTexGenRules, cached in <out>\lodlite\texgen.derived).
std::optional<lod::TexGenRules> loadTexGen(const Args& a, const vfs::Mo2Instance& mo2, const vfs::AssetSource& assets, const std::vector<std::string>& plugins);

// Which LOD model files the fit picked over the path-order one (lod::LodModelIndex::fitStats); nothing
// when no name had several files.
void printLodFitPicks(const lod::LodModelIndex& idx);

// A real file path, or a Data-relative path resolved through the instance (loose, then BSAs).
std::optional<std::vector<uint8_t>> readAny(const Args& a);

// --world as a list (W1,W2); empty for "all".
std::vector<std::string> worldList(const Args& a);

// Plugin names in load order.
std::vector<std::string> pluginNames(const std::vector<std::pair<std::string, fs::path>>& files);

// The commands (main.cpp's table).
int vcprobe(const Args& a);
int nifdump(const Args& a);
int topng(const Args& a);
int nifmesh(const Args& a);
int bake(const Args& a);
int treecheck(const Args& a);
int impostor(const Args& a);
int chunk(const Args& a);
int rules(const Args& a);
int worldLod(const Args& a);
int pbrCheck(const Args& a);
int listFolder(const Args& a);
int scan(const Args& a);
int audit(const Args& a);
int lodcompare(const Args& a);
int sizes(const Args& a);
int altTextures(const Args& a);
int oracle(const Args& a);
int refs(const Args& a);
int outStats(const Args& a);
int terrainTile(const Args& a);
int occlusion(const Args& a);

}
