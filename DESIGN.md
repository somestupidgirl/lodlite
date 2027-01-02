# lodlite design

## Principle
LOD is a function of (load order, assets). Everything is derived from the resolved records and the winning files, cached by content hash, and rebuilt only where an input changed. No generated plugin (no DynDOLOD.esm/esp, no Occlusion.esp).

## Layers
1. **Sources**: plugin reader + load order (runtime FormIDs, ESL slots), file access (engine VFS in game; `Mo2Instance` offline).
2. **World model**: winning base objects, placements per worldspace, landscape per cell. Read in parallel, merged in load order (1336 plugins: ~3 s).
3. **Asset cache** (per asset, like PGLite): LOD mesh per base object (mod-provided LOD model, a `lodlite` override, or auto-simplified full model), impostors for trees and large objects, LOD textures, terrain tiles. Keyed by the asset's hash, so a mod change only rebuilds its own assets.
4. **Cluster builder**: groups placements into chunks; each chunk carries a hash of its inputs (placements, LAND, asset hashes) and is rebuilt only when that hash changes. Moved, deleted or added references and edited landscape all show up as hash changes.
5. **Render backend**, two options behind one interface:
   - *Engine backend*: feeds the game's own object/terrain LOD system, so fog, weather, lighting, ENB, Community Shaders and seasons keep working.
   - *Own GPU backend* (later, if the engine's limits bite: 4 fixed levels, chunk popping, LOD shader): instanced draws, impostors, continuous terrain. Placement changes become an instance-buffer update.
   Which one ships first is decided by the reverse engineering in M2.
6. **Runtime state**: enable/disable, enable parents, quest changes toggle visibility per placement (DynDOLOD needs a DLL + scripts for this).

## Mod author format (optional)
A mod may ship `lodlite/` with per-asset overrides (LOD meshes, impostors) and rules (JSON). Resolved by normal file priority, never by replacing whole chunks. Existing LOD inputs (STAT MNAM models, `meshes/lod`, LOD model libraries) are read as they are.

## Findings (2026-11-17: IDA on SkyrimSE 1.6.1170 + DynDOLOD/UESP/CommonLib docs)
- Engine loads object LOD per quadtree node (`BGSTerrainNode`, levels 4/8/16) from `Meshes\Terrain\<WS>\Objects\<WS>.<lvl>.<x>.<y>.BTO` through a BSResource entry DB (async). Path builder 0x140514D90, loaders 0x1404FD120 / 0x1404FD310 (sync/async). Terrain .BTR/.DDS and tree .BTT/.LST/atlas use the same family of paths. Without `LODSettings\<WS>.LOD` nothing loads.
- BTO = NiNode "obj" > BSMultiBoundNode > BSSubIndexTriShape. The shape name chooses the variant: `obj`, `objHD`, `objSnow`/`objSnowHD`/`objAsh`/`objAshHD`, `objpassthru`, `treepassthru`, each optionally `-LargeRef`. Post-load pass 0x1404FDCF0 adds an alpha-test property to every shape and swaps the snow/ash materials by name. Shader: BSLightingShaderProperty with SLSF2 LOD_Objects (vanilla LOD technique: no PBR, no parallax, no sRGB).
- A BTO may also contain full-shader shapes (DynDOLOD's ultra trees with PBR do this), so PBR near LOD is possible inside the engine path at some cost.
- Occlusion = per-CELL TVDT (684 bytes, LOD visibility of 4x4..32x32 blocks). The cell loader (0x1402B2640) copies it into the cell's runtime data, so we can compute it ourselves and inject it in memory: no Occlusion.esp.
- Large references (WRLD RNAM, `uLargeRefLODGridSize`): engine hides `-LargeRef` LOD per ref (`BSDistantObjectLargeRefExtraData`); buggy (non-ESM overrides, initially disabled, enable parents) and the main z-fighting source. We avoid depending on it.
- Z-fighting sources: full model + LOD drawn together during cell attach; large-ref bugs; object LOD vs terrain LOD generated from different data; terrain LOD heights vs real terrain; depth precision (default fNearDistance 5; Skyrim Reversed-Z fixes precision separately).
- PBR "gray LOD": the LOD shader is vanilla; generators linearise PBR albedo and leave brightness to a hand-tuned "PBR Scale"/gamma, and ignore _rmaos.
- No existing SKSE plugin generates LOD at runtime (PenguLOD is offline).

## Decisions from the findings
- Engine backend first, our own cache files (or in-memory nodes) in the engine's formats; own GPU renderer stays the later far-field option.
- Terrain LOD, object LOD and occlusion all come from the same world model in the same build: object triangles under the terrain are clipped against the exact heights, so they cannot disagree.
- No dependency on the large-reference system; per-reference hiding of LOD is ours (to RE: segment hiding in BSSubIndexTriShape). Plan: the mid ring below.
- LOD textures are material-aware: PBR albedo plus rmaos (AO, roughness) baked to what the vanilla LOD shader expects, per material, no global gamma knob. Level-4 PBR shapes may use the full lighting shader.
- No PGLite or PGPatcher dependency: materials are read from the textures and meshes themselves. When PGLite is installed, its TruePBR rules (PBRNifPatcher JSONs, mod rules, PGPatcher's match ranking) are applied to the full models LOD reads, as PGLite does in game, so LOD matches the PBR the game draws whether or not a PGPatcher output exists. Each world records what those rules do to the meshes it reads (`lodlite\<world>.deps`), so adding, updating or configuring PGLite rebuilds only worlds and chunks whose models it changes.
- Seasons of Skyrim configs are compared by what they do to a world, too: each world records the seasonal swaps of the objects and land textures it uses (`lodlite\<world>.inputs`), so the winter swap list Seasons of Skyrim rewrites after a load order change rebuilds only worlds where a swap differs.
- Object LOD textures share one atlas per world with stable slots: chunks record their slot ids, so a texture change repaints one page and rebuilds only the chunks that use it, never the whole world.

## Mid ring: our replacement for large references (prototype built 2026-11-18, not tested in game)
Engine large refs keep full models of listed refs loaded out to `uLargeRefLODGridSize` (9 here) and hide their `-LargeRef` LOD per cell. Each of its rules was hidden and cost a debugging session: only refs whose winning record is in a master-flagged plugin stay large; zero entries in a cell's filtered list count as pending forever; a node's segments are only revisited when its level changes; child-world refs are never large. The idea is kept (landmarks at full quality, with PGLite's meshes, past uGrids); the engine's version is replaced by one whose rules are ours and logged. `uLargeRefLODGridSize` stays as it is: the ring is the engine's large-ref grid.

- **Engine side off, per cell:** when a listed world's cell enters the large-ref grid, the DLL empties the cell's filtered list before the engine starts the countdown (nothing loads or is marked large) and holds the countdown at "counting" until our models are in.
- **Selection (CLI, `lod/MidRing`):** the RNAM lists of every plugin (what their authors marked large), whatever plugin wins the record, the world's own refs, always present, with a model. Tamriel: 33122 refs in 5979 cells. Written to `Data\lodlite\<world>.ring` (FormKeys, cell, transform). `world --large-refs engine` keeps the engine's large refs. Later: own criterion (bounds, height over terrain), child worlds (Dragonsreach) and switchable refs.
- **Model resolution at runtime:** the full model comes from the base object as it is in game, so PGLite's meshes and SkyPatcher model edits apply. Base Object Swapper swaps are not seen for unloaded refs.
- **Runtime (DLL, `lod/MidRing`):** a loader thread of ours loads and copies the models (Havok's per-thread memory set up the engine's way, `engine/HavokThread`: havok data in a NIF allocates through it); the main thread attaches the finished copies every frame after rendering (`engine/Frame`; not SKSE AddTask: it runs on the job threads, alongside the renderer; loading on the main thread froze frames up to 1.1 s) (the clone keeps its BSFadeNode root, flagged kIgnoreFade so it never fades: shapes read their fade through it; no collision); the copies go under one node below TES::objRoot, where cells attach. A copy is culled while its real ref has 3D. When every copy of a cell is in, the cell's countdown is set to expired and its segments refreshed: the -LargeRef LOD hides. When the cell leaves the grid the copies go (hooks on the calls to ID 18237) and the engine draws the LOD again.
- **Log:** `ring: x,y N models in (ms), LOD hidden` per cell, load failures (that cell keeps its LOD), the thread each callback runs on.
- **Unknowns, first test:** lighting, fog and shadows on the copies outside loaded cells; the callbacks' threads; load time and memory compared with engine large refs; a gap between a copy culled and the real ref drawn.
- **Done when:** no gaps or doubles from any side at Whiterun and on mountains, frame time the same or better than engine large refs, and the log accounts for every cell. Then the large-ref-only code (master-flag filter, zero-entry patch) goes.

## Octahedral impostors (started 2026-11-29)
Replace the two crossed tree cards (and later isolated mid-size objects at L8/L16) with one camera-facing quad that blends three pre-rendered views. lodlite bakes; our Community Shaders fork draws.
- Bake (built): `lod/Impostors`: N x N views over the upper hemisphere (hemi-octahedral grid, edge frames on the horizon), every frame framed on the model's bounding sphere (`BakeSettings::sphere`), unlit albedo (the shader lights the baked normals), soft coverage. Sheet: albedo + A coverage; model-space normal + A depth. `renderImpostor` is the runtime blend on the CPU (3 frames, barycentric weights, per-frame plane reprojection, optional depth parallax step): the spec the HLSL is checked against. `lodlite_cli impostor` bakes one model and scores the blend against true renders (coverage IoU, colour error) over 20 directions.
- First numbers (srg_treepineforest01): 8x8 x 96 px: IoU 0.866 (flat frames 0.829); 12x12 x 96: 0.905; 12x12 x 64: 0.914 (min 0.850), colour error 0.006. One parallax step adds about 0.04. 12x12 is the default to aim for.
- Next on the bake: frames fitted to a vertical cylinder instead of the sphere (a pine fills ~20% of a sphere frame's width; at the L4 boundary a pine is ~300 px tall on screen), sheets packed into atlas pages, content-keyed cache like TreeImpostorCache.
- Chunk output (planned): one quad per ref, all four vertices at the object centre (zero area: drawn by a stock shader it is invisible, never garbage); per-object data in the free vertex fields (corner, size, yaw, sheet rect). Own shape name so the runtime can tell it apart.
- CS side (planned, own branch `impostors` of the skinflow\cs fork, opt-in in MERGE_BRANCHES): Lighting flag bit 5 (free in every branch; vanilla leaves 5-8 unused, CS uses 3-4) as define IMPOSTOR, OR'ed into the LODObjects descriptors by a SetupGeometry hook for impostor shapes (fur's pattern; the vanilla technique table cannot take a new technique). Stock LOD draws untouched.

## Milestones
- [x] M1 world model: plugin reader, load order, Tamriel scan. Chunk coverage matches DynDOLOD's output at levels 4/8/16.
- [ ] M2 reverse engineer the engine's object and terrain LOD loading; pick the first backend; swap one chunk built by us into the game.
- [ ] M3 asset cache: LOD meshes from MNAM / LOD libraries; auto-simplify (meshoptimizer) when none exists. Needs BSA reading.
- [~] M4 incremental chunks + cache on disk; first full build time. Object LOD done 2026-11-17 (`buildWorldLod`): Tamriel 716 chunks (4/8/16) in 114 s cold, 31 s with nothing changed (20 s of it the offline MO2 file scan), one LOD model changed = 57 chunks in 3.3 s. Open: impostor keys re-read meshes and textures (8 s), the atlas repacks when a tree model is added (all tree chunks rebuild). 2026-11-18: no change 1.2 s (whole-build inputs key from file listings, before any plugin is parsed), full chunk check 5 s (FormKey-stable chunk hashes, texture content memo by stamp, MO2 file index), PBR copies re-encoded only when their bytes change. Open: the tree atlas repack. Object LOD atlas 2026-11-18 (`ObjectAtlas`, stable slots): shapes per level 6203/1969/842 vs DynDOLOD 6356/2493/423; full world build 52 s (atlas first fill 28 s). Stand-ins moved from lodlite.esp to the SKSE plugin: no generated plugin at all now. All worlds 2026-11-18: 42 worlds (every world with a LODSettings file, minus parent-LOD children and BSHeartland, whose shipped LOD is LOD-only content), chunk grid from LODSettings; no change 0.9 s, cold about 10 min.
- [ ] M5 terrain from LAND (heights, normals, vertex colours, texture layers).
- [ ] M6 impostors for trees and large objects, rendered with the game's own shaders.
- [~] Runtime generation, MVP 2026-11-18: an MO2 plugin runs the incremental build before each game start (MO2 maps the mod folders into Data after its about-to-run callbacks, so new files are seen). In-game rebuilds (LOD nodes reloaded in a running game) and non-MO2 setups come later; an SKSE trigger at startup would serve setups whose Data folder is real (Vortex hardlinks).
- [ ] M7 runtime state (enable/disable), parent-worldspace LOD, seasons.
