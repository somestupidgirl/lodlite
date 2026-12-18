# EasyLod - lodlite

Zero-plugin, incremental distant LOD builder and SKSE runtime for **Skyrim Special Edition (AE 1.6.1170 or 1.7.104)** + **Mod Organizer 2**, by **Mentally0Unstable**.

lodlite automatically builds object, tree, and terrain LOD directly from your active MO2 load order before the game launches — rebuilding only what changed (~2 seconds when nothing changed) — replacing the manual TexGen / DynDOLOD / xLODGen output workflow with **no generated `.esm`/`.esp` plugins**.

## Features

- **One-button incremental LOD in MO2:** Runs automatically before `skse64_loader.exe` / `SkyrimSE.exe` starts (or on demand from MO2's Tools menu → `lodlite: Update LOD`). Rebuilds only chunks/tiles whose plugins, meshes, textures, or BOS swaps changed.
- **Zero generated plugins:** No `DynDOLOD.esm`, `DynDOLOD.esp`, or `Occlusion.esp`. Safe to enable, disable, or update mid-playthrough without affecting save plugin order.
- **Object LOD + AutoLod:** Uses shipped `_lod` models from vanilla/mods when available and automatically simplifies full models with `meshoptimizer` when none exist (with refraction shader filtering, ground-blend skirt removal, MODS alternate textures, BOS `_SWAP.ini` support, and BC7 object atlasing).
- **Tree LOD:** GPU-baked crossed-card tree impostors cached by content hash, matching the active modlist's exact tree meshes and textures.
- **Ultra tree LOD (optional):** With the MO2 setting `ultra_trees` (CLI `--ultra-trees 4`, or a list of levels such as `4,8`), trees that have a DynDOLOD-style 3D tree LOD model (`<tree>_<CRC32>passthru_lod.nif` or `<tree>passthru_lod.nif`, hybrid models included, from tree LOD packs) show that model in the object LOD of those levels instead of a billboard. The CRC32 must match a copy of the full tree model. A model is used only when all of its textures exist, so a hybrid model without its TexGen trunk billboards stays a billboard. Trees under the tree LOD minimum height (300 units, as for billboards) get no 3D model either. Other levels keep billboards. The settings `crown_brightness`, `trunk_brightness` and `flat_trunk_brightness` (CLI `--crown-brightness` and so on; DynDOLOD's CrownBrightness, TrunkBrightness and FlatTrunkBrightness; default 1.0) multiply the vertex colours of tree LOD model shapes named *crown*, *trunk* or *flattrunk*. DynDOLOD's other shape-name terms work in any object LOD model: *passthru*, *noatlas*, *usemipmaps*, *noreuv*, *fixednormals* and *spherenormals* (DESIGN.md has what each does in lodlite).
- **Terrain LOD:** Generates `.btr` terrain & water meshes (including water-only ocean tiles) plus linear-light diffuse and normal maps directly from `LAND` records, matching TruePBR / Community Shaders landscapes.
- **Seasons of Skyrim:** When `po3_SeasonsOfSkyrim.dll` is installed, builds seasonal object and terrain LOD (`*.WIN.bto`, `*.WIN.btr`, `*.WIN.dds`, …) for every season the calendar can show, from the `Data\Seasons\*_WIN/SPR/SUM/AUT.ini` base-object and landscape-texture swaps, in the worldspaces listed in `po3_SeasonsOfSkyrim.ini`. Terrain tiles that a season does not change are hard-linked to the default tiles, so they take no extra disk space.
- **PGLite / TruePBR aware:** Reads `PBRNifPatcher` configs directly so distant object and terrain LOD follow your PBR setup without needing pre-patched meshes.
- **Standalone texture stitching:** Automatically derives stitch rules from shipped LOD textures and synthesizes `*noalpha` textures without requiring `DynDOLOD` to be installed (if `Tools\DynDOLOD\Configs` is present, its rules are used as an optional bonus).
- **SKSE Runtime (`lodlite.dll`):**
  - **MidRing:** Replaces Skyrim's buggy large-reference loader with a multithreaded Havok-safe full-model clone ring across all plugins (fixes non-ESM / overridden large refs and gives TruePBR across `uLargeRefLODGridSize`).
  - **StandIns:** Keeps child-world city LOD visible in loaded exterior cells without an ESP.
  - **Dynamic LOD:** Runtime quest-stage / enable-parent switching and night-glow LOD clones.

## Requirements

- **Skyrim Special Edition 1.6.1170 or 1.7.104 (AE)**: the SKSE plugin's offsets are checked for these two builds only.
- **SKSE64** for your game build (2.2.6 for 1.6.1170, 2.3.1 for 1.7.104).
- **Address Library for SKSE Plugins (AE)**.
- **Mod Organizer 2** (MO2 2.5+).
- **Recommended:** **LOD Refresh Bug Fix** (`SkyrimLODFixes.dll`) — fixes vanilla engine LOD manager cleanup on fast-travel/worldspace changes and a tree-LOD culling race crash.
- **Recommended asset packs (keep enabled):** `DynDOLOD Resources SE` and any static `_lod` mesh packs your modlist uses (`Far Object LOD Improvement Project`, `ERM`, `Mountain LOD Helper`, etc.). These are input mesh libraries, not tool outputs.
- **Terrain LOD beyond the map border:** keep Sheson's `SSE Terrain Tamriel` (or `SSE Terrain Tamriel Extend`) mod enabled in MO2's left pane. Its plugin can stay **unticked**, as with xLODGen: lodlite then reads it for terrain LOD only, and the game never loads it. Ticked, it is read like any plugin.

## Installation

There are two files to install:

1. **SKSE Plugin (`EasyLod-lodlite-SKSE-<version>.zip`)**
   - Install with **Mod Manager Download** in MO2 like any regular SKSE mod (provides `SKSE\Plugins\lodlite.dll` and `lodlite.ini`) and enable it.
2. **MO2 Plugin (`EasyLod-lodlite-MO2-Plugin-<version>.zip`)**
   - **Manual Download**: extract the `lodlite` folder (`__init__.py` and `lodlite_cli.exe`) into `<Your MO2 Instance>\plugins\lodlite\`.
   - Restart Mod Organizer 2 so it loads the plugin.
3. **Disable old generated LOD outputs** (so they don't conflict with `lodlite - Output`):
   - Disable `DynDOLOD Output` (and `DynDOLOD.esm` / `DynDOLOD.esp` / `Occlusion.esp` if starting a new save or after cleaning).
   - Disable `DynDOLOD DLL NG`.
   - Disable `TexGen Output`.
   - Disable `xLODGen Output`.
4. **Launch Skyrim via MO2:**
   - On first launch, lodlite automatically creates and enables the mod `lodlite - Output` at highest priority and builds LOD for all worldspaces in your load order (~5–10 minutes cold on large modlists; ~2 seconds on subsequent launches with no changes).
   - You can also run updates manually via MO2's **Tools → lodlite: Update LOD**.

## Configuration

- **Runtime (`Data\SKSE\Plugins\lodlite.ini`):** Toggle `[MidRing]`, `[StandIns]`, and `[Dynamic]`, or adjust `fDistanceScale`, `fNightStart`, `fNightEnd`, and `iMaxActive`.
- **MidRing performance tuning:** MidRing uses your existing `SkyrimPrefs.ini` `[General] uLargeRefLODGridSize` (e.g. `11`, `9`, `7`, or `5`). Lowering it reduces distant full-model GPU load; setting `[MidRing] bEnabled = 0` falls back to vanilla engine large refs.
- **MO2 plugin settings:** In MO2 **Settings → Plugins → lodlite**, configure `output_mod`, `runtime_mod`, `executables`, `terrain_vertex_colors`, and `seasons` (seasonal LOD for Seasons of Skyrim; CLI `--seasons 0|1`). Unchecking the `lodlite - Output` mod in MO2 turns lodlite builds off cleanly.
- **Logs:**
  - Build log: `<MO2 Instance>\logs\lodlite.log`
  - Runtime SKSE log: `Documents\My Games\Skyrim Special Edition\SKSE\lodlite.log`

## Current Alpha Limitations

- **Skyrim AE 1.6.1170 / 1.7.104 + MO2 only** (no SE 1.5.97, VR, or Vortex plugin yet).
- **Dynamic LOD animations** (e.g. spinning windmill sails at LOD distance) are still work-in-progress; quest-stage switching and night-glow LOD are active.
- **Occlusion (`TVDT`)** is not injected yet (parked unless performance testing shows a need).
- **Seasons of Skyrim:** Seasonal LOD covers object and terrain LOD, and the SKSE runtime's mid ring, stand-ins and dynamic LOD: each season with object LOD gets its own lists and stand-in models, and the runtime uses the current season's (worked out from `po3_SeasonsOfSkyrim.ini` and the in-game month, as the plugin does). After a change of season, cells already in the mid ring and loaded cells' stand-ins switch over as they reload. Each season gets its own object atlas, and a cold build takes about one extra object LOD build per season. The plugin turns seasonal LOD on based on Tamriel's files, so Tamriel must be in each season's `Worldspaces`.
- **City LOD sheets without `TexGen Output`:** Far city sheets beyond `MidRing` fall back to `DynDOLOD Resources SE` textures rather than 3D-rendered TexGen sheets.

## Building From Source

Windows, Visual Studio 2022 (MSVC), CMake, Ninja, and vcpkg (manifest mode):

- CLI: `build.cmd Release` → `build\Release\lodlite_cli.exe`
- SKSE runtime: clone the `ng` branch of [alandtse/CommonLibVR](https://github.com/alandtse/CommonLibVR/tree/ng) (CommonLibSSE-NG with 1.6.1170 and 1.7.104 support, 21.0.0 or later) into `runtime\extern\CommonLibSSE-NG` with its submodules (or set `COMMONLIB_SSE_PATH`), then run `runtime\build.cmd Release` → `runtime\build\Release\lodlite.dll`
- Release archives: `tools\package.ps1` → `out\release\EasyLod-lodlite-SKSE-<version>-alpha.zip` & `EasyLod-lodlite-MO2-Plugin-<version>-alpha.zip`

## Credits

- **nifly** by ousnius (GPL-3.0) — NIF reading and writing.
- **meshoptimizer** by Arseny Kapoulkine (MIT) — terrain and AutoLod mesh simplification.
- **DirectXTex** (MIT) — DDS encoding/decoding and linear-light mip generation.
- **CommonLibSSE-NG** (MIT) — SKSE AE runtime integration.
- Terrain LOD material selection and texture baking logic ported from **PenguLOD** (GPL-3.0). Occlusion TVDT layout learned from **PenguLOD** and **AnvilLOD** (GPL-3.0) and validated against xLODGen / DynDOLOD by Sheson.

## License

**GNU General Public License v3.0** — see [LICENSE](LICENSE) (required by [nifly](https://github.com/ousnius/nifly) and terrain bake portions ported from PenguLOD).
