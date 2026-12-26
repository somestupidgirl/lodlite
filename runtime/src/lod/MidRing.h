#pragma once
// Mid ring: full models of landmark references (walls, mountains) drawn in the large-ref grid
// outside the loaded cells, in place of the engine's large references (src/lod/MidRing.h on the
// CLI side picks the refs and writes Data\lodlite\<world>.ring).
//
// A listed cell that enters the large-ref grid is taken from the engine (engine/LargeRefLod): the
// engine loads none of its refs as large and keeps its -LargeRef LOD drawn. A loader thread (set up
// with Havok's per-thread memory, engine/HavokThread) loads each ref's full model (the base object's
// model in game, so PGLite and SkyPatcher apply) and copies it; the main thread (engine/Frame) puts
// the copies under one node below the scene's object root at the refs' transforms.
// Once every copy of a cell is in, its -LargeRef LOD is hidden. A copy is culled while the real
// ref is drawn (attached cell, faded in), so the two never draw together. When the cell leaves the grid
// the copies go and the engine draws the LOD again.
//
// Log lines start "ring:" (one per cell when its copies are in, model failures, thread checks).

namespace lodlite::engine {
class LargeRefListener;
}

namespace lodlite::lod {

// The listener to pass to engine::InstallLargeRefLodFix.
engine::LargeRefListener* MidRingListener();

// Hides/shows the mid-ring root while the World Map (MapMenu) is open.
void SetMidRingMapOpen(bool a_open);

}
