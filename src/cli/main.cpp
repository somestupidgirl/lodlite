// lodlite_cli: runs the core against an MO2 instance outside the game.
//   lodlite_cli scan --instance "<MO2 Instance>" [--profile NAME] [--world Tamriel]
// One file per command (Cli.h); this one picks the command and prints the usage.
#include "Cli.h"

#include <cstdio>
#include <exception>
#include <print>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>

// Hint NVIDIA Optimus and AMD Switchable Graphics to route lodlite_cli to the discrete GPU
// instead of an integrated GPU (prevents WDDM TDR 0x887A0005 during BC7 atlas compression).
extern "C" {
	__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
	__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

using namespace lodlite::cli;

namespace {

	// Arguments a command cannot run without; missing ones print the usage.
	enum Needs : unsigned { kInstance = 1, kOut = 2, kTarget = 4, kCompare = 8, kReport = 16 };

	struct Command {
		const char* name;
		int (*run)(const Args&);
		unsigned needs;
		const char* usage;  // after "lodlite_cli "; null: not listed
	};

	constexpr Command kCommands[] = {
		{"scan", scan, kInstance,
			"scan --instance <MO2 dir> [--profile NAME] [--world EDID]: load order and world record counts"},
		{"chunk", chunk, kInstance,
			"chunk --instance <MO2 dir> [--world EDID] --level 4 --x X --y Y [--compare <bto>] [--out <mod dir>] [--report <txt>] [--trees 0|1] [--ultra-trees 4] [--crown-brightness 1] [--trunk-brightness 1] [--flat-trunk-brightness 1] [--size <tree view px>] [--auto-lod 0|1] [--lod-pick-fit 0|1] [--texgen 0|1] [--texgen-program 0|1] [--texgen-derive 0|1]"},
		{"world", worldLod, kInstance | kOut,
			"world --instance <MO2 dir> [--world EDID] --out <mod dir> [--exclude-worlds W1,W2] [--levels 4,8,16] [--map-lod32 0|1] [--threads N] [--trees 0|1] [--clip 0|1] [--auto-lod 0|1] [--lod-pick-fit 0|1] [--texgen 0|1] [--texgen-program 0|1] [--texgen-derive 0|1] [--terrain-tiles 0|1] [--terrain-vertex-colors 0|1] [--seasons 0|1] [--force 1] [--compare <objects dir>] [--report <tsv>]"},
		{"audit", audit, kInstance,
			"audit --instance <MO2 dir> [--world EDID] [--level 4] [--lod-pick-fit 0|1] [--size <min visible size, default 512>] [--report <tsv>] [--file <full model> --lod <LOD model>]"},
		{"sizes", sizes, kInstance,
			"sizes --instance <MO2 dir> [--world EDID] [--level 4]   (per base: built/tree, size of its refs)"},
		{"alttex", altTextures, kInstance,
			"alttex --instance <MO2 dir> [--world EDID] [--level 4] [--report <tsv>]   (built refs whose base puts texture sets on shapes: MODS)"},
		{"oracle", oracle, kInstance,
			"oracle --instance <MO2 dir> [--world EDID] [--levels 4,8,16] [--lod-pick-fit 0|1] [--compare <LODGen export txt>] [--report <tsv>]"},
		{"refs", refs, kInstance,
			"refs --instance <MO2 dir> [--world EDID] (--level N --x X --y Y | --file <model path text>) [--terrain 1: each LOD candidate of the area with the terrain height under it]"},
		{"nifdump", nifdump, kTarget,
			"nifdump --file <path or Data-relative path> [--instance <MO2 dir>] [--size <max blocks, default 200>]"},
		{"topng", topng, kOut | kTarget,
			"topng --file <dds path or Data path> --out <png> [--instance <MO2 dir>]"},
		{"nifmesh", nifmesh, kTarget,
			"nifmesh --file <nif path or Data path> [--world <shape name filter>] [--instance <MO2 dir>] [--size <vertices listed per shape, default 64>]"},
		{"rules", rules, kInstance,
			"rules --instance <MO2 dir> [--texgen-rules <dir>] [--compare <mod dir left out, e.g. TexGen output>] [--report <tsv>] [--derive 1: rules derived from the shipped copies vs TexGen's]: where TexGen's LOD texture rules come from, what a build without the DynDOLOD program folder loses"},
		{"files", listFolder, kInstance | kTarget,
			"files --instance <MO2 dir> --file <Data folder> [--size <max listed, default 200>]: files below a folder and where each comes from"},
		{"bake", bake, kInstance | kOut | kTarget,
			"bake --instance <MO2 dir> --file <tree model> --out <dir> [--views <near leaf cards>] [--size 384]: one tree's LOD cards"},
		{"treecheck", treecheck, kInstance,
			"treecheck --instance <MO2 dir> [--world EDID | --file <tree model> --out <dir: PNGs of model / near / far, lit as in game with the sun around>] [--report <tsv>]: how much each tree's LOD cards cover, and how bright they are, against its full model, seen from around"},
		{"impostor", impostor, kInstance | kOut | kTarget,
			"impostor --instance <MO2 dir> --file <model> --out <dir> [--views <frames per side, default 8>] [--size <frame px, default 96>]: octahedral impostor sheet (albedo, normal, depth PNG) and its blend checked against true renders (*_check.png: truth / blend pairs)"},
		{"terraintile", terrainTile, kInstance,
			"terraintile --instance <MO2 dir> [--world EDID] [--level 4] [--x X --y Y] [--error <units>, 0: full grid] [--out <dir>] [--report <tsv>] [--layers 1: the LAND texture layers and their materials instead] [--textures 1 [--size 512] [--normal-detail 0: slope only] [--terrain-vertex-colors 0|1] [--png <dir>]: bake the diffuse and normal textures instead (--out writes the DDS), next to the installed ones]: terrain LOD meshes from the exact heights, measured against them with the installed terrain LOD (.btr)"},
		{"occlusion", occlusion, kInstance | kCompare,
			"occlusion --instance <MO2 dir> --compare <plugin, e.g. Occlusion.esp> [--world Tamriel|all|W1,W2] [--sample N] [--occ radius=100,clearance=3072,eye=0,targets=32,samples=4,block=1,noland=<height>,lodwater=1] [--terrainlod 0|1 (cells without LAND: the terrain LOD tiles' heights, default 1) [--terrainlod-skip <folder: another generator's terrain LOD>]] [--objects <output folder: object LOD heights> [--withtrees 1]] [--clearances <tsv>] [--report <tsv>] [--out <dir>: a PNG per computed cell]: its TVDT/MHDT per world, read with the world's LODSettings tree (nodes not the OR of their children: 0 when read right)"},
		{"outstats", outStats, kTarget,
			"outstats --file <output mod dir> [--report <json>]: object chunk totals per world and level, structure checks"},
		{"lodcompare", lodcompare, kInstance | kOut,
			nullptr},
		{"vcprobe", vcprobe, kInstance | kCompare | kReport,
			nullptr},
		{"pbrcheck", pbrCheck, kInstance | kCompare,
			nullptr},
	};

	bool has(const Args& a, unsigned needs)
	{
		return (!(needs & kInstance) || !a.instance.empty()) && (!(needs & kOut) || !a.out.empty()) && (!(needs & kTarget) || !a.target.empty()) &&
			(!(needs & kCompare) || !a.compare.empty()) && (!(needs & kReport) || !a.report.empty());
	}

}

namespace {

int runMain(int argc, char** argv)
{
	// Unbuffered: progress lines reach a redirected log as they are printed, so a stall is visible.
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	Args a;
	try {
		a = parse(argc, argv);
		for (const auto& c : kCommands)
			if (a.command == c.name && has(a, c.needs))
				return c.run(a);
	} catch (const std::exception& e) {
		std::println(stderr, "error: {}", e.what());
		return 2;
	}
	bool first = true;
	for (const auto& c : kCommands)
		if (c.usage) {
			std::println("{}lodlite_cli {}", first ? "usage: " : "       ", c.usage);
			first = false;
		}
	return 1;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv)
{
	SetConsoleOutputCP(CP_UTF8);
	std::vector<std::string> storage;
	storage.reserve(static_cast<size_t>(argc));
	for (int i = 0; i < argc; ++i) {
		const wchar_t* w = wargv[i];
		const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
		std::string s(n > 1 ? static_cast<size_t>(n - 1) : 0, '\0');
		if (n > 1)
			WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
		storage.push_back(std::move(s));
	}
	std::vector<char*> argv;
	argv.reserve(storage.size());
	for (auto& s : storage)
		argv.push_back(s.data());
	return runMain(argc, argv.data());
}
#else
int main(int argc, char** argv)
{
	return runMain(argc, argv);
}
#endif
