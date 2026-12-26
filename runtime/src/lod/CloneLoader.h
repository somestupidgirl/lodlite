#pragma once
// Shared background NIF loader, clone post-processor (MODS texture swaps, directional material),
// FormKey lookup, and main-thread scene-graph attach/detach queue used by MidRing and DynamicLod.

#include "lod/DirectionalMaterial.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace lodlite::lod
{
	// The runtime FormID of a form a plugin defines, whether or not the form is in memory now
	// (refs of unloaded cells are not). 0 when the plugin is not loaded.
	RE::FormID ResolveFormId(std::string_view a_plugin, std::uint32_t a_local);

	// Parses a whole hex field; nullopt on trailing garbage or overflow.
	std::optional<std::uint32_t> ParseHex(std::string_view a_text);

	// True when a mid-ring or dynamic copy of a_ref should be culled: either the real ref is
	// disabled (quest/script hid it), or its real 3D is attached in a loaded cell and faded in.
	bool ShouldCullCopyForRef(RE::FormID a_ref);

	// Applies TESModelTextureSwap (MODS) alternate texture sets from a_base onto cloned geometries
	// via Skyrim's native TESModelTextureSwap::Apply (REL::ID 14837), which handles unique material
	// cloning, ClearTextures + LoadTextureSet (preserving Community Shaders TruePBR hooks),
	// NullTextureSet culling, SetupGeometry, and FinishSetupGeometry.
	// Must run on the main thread. Returns the number of matched alternate-texture slots.
	std::size_t ApplyTextureSwaps(RE::NiAVObject& a_copy, const RE::TESBoundObject* a_base);

	// Starts NiTimeControllers, preserves selective-update & property-controller flags required
	// by NiMultiTargetTransformController and BSGeometry::UpdatePropertiesControllers, and
	// activates default idle/loop NiControllerManager sequences (e.g. windmill fans whose AnimIdle
	// sequence is normally triggered by a Havok behavior graph). When a_stripParticles is true,
	// stops and culls NiParticleSystem emitters (distant waterfall splash clouds).
	// Must run on the main thread. Returns the number of NiControllerManager sequences activated.
	std::size_t StartCloneAnimations(RE::NiAVObject* a_root, bool a_stripParticles = false);

	struct CloneRequest
	{
		std::string model;                                   // meshes-relative path
		const RE::TESBoundObject* base = nullptr;            // for MODS texture swaps and STAT MATO
		bool applyTextureSwaps = true;
		bool applyDirectionalMaterial = true;
		bool priority = false;                               // jump to front of loader/delivery queues (active-cell stand-ins)
		// Optional quick liveness check run on the loader thread before touching BSModelDB,
		// so jobs for cells/worlds that already left are skipped without disk I/O.
		std::function<bool()> isLive;
	};

	struct CloneResult
	{
		RE::NiPointer<RE::NiNode> node;  // null when the model failed to load
		double loadMs = 0.0;
		std::size_t swappedShapes = 0;
		std::uint32_t orderedNodes = 0;  // BSOrderedNode count (each claims a slot in Skyrim's 512-entry GeometryGroup pool)
		DirectionalMaterial material = DirectionalMaterial::kNone;
	};

	// Ensures the shared Havok loader thread and FramePoint pump are running. Safe to call
	// multiple times from the main thread (starts on the first FramePoint tick).
	void StartCloneLoader();

	// True once the Havok loader thread failed to initialize (callers should fall back).
	bool CloneLoaderFailed();

	// Queues a NIF to load and clone on the Havok loader thread; a_onReady runs on the main thread
	// inside FramePoint (budgeted per frame to avoid attach hitches).
	void QueueCloneLoad(CloneRequest a_req, std::function<void(CloneResult)> a_onReady);

	// Queues a scene-graph node to be detached on the main thread inside FramePoint, so callers
	// invoked under engine locks (e.g. BGSLargeRefData spinlock) never mutate the scene graph.
	void QueueDetach(RE::NiPointer<RE::NiNode> a_node);

	// Registers any BSWaterShaderProperty geometries in a_root with TESWaterSystem using a_baseId's
	// TESWaterForm (falling back to a_world's water type / DefaultWater) so cloned ponds, pools, and
	// streams receive proper water materials and reflections instead of rendering black.
	// Must run on the main thread AFTER world transforms are updated.
	std::size_t RegisterWaterShapes(RE::NiAVObject& a_root, RE::FormID a_baseId, RE::TESWorldSpace* a_world);

	// Unregisters any BSWaterShaderProperty geometries in a_root from TESWaterSystem.
	// Must run on the main thread before detaching/destroying the node.
	void UnregisterWaterShapes(RE::NiAVObject& a_root);

	// Number of jobs currently waiting for the loader thread.
	std::size_t CloneLoaderQueued();
}
