#pragma once
// The resolved world: what every LOD consumer reads. Built from the load order;
// later plugins override earlier ones, exactly as the game resolves them.
#include "esp/FormKeys.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::world {

enum class BaseKind : uint8_t { Static, MovableStatic, Tree, Activator, Furniture, Door, Container, Flora, Light };

// Record signature of a kind.
inline const char* baseKindName(BaseKind k)
{
	static constexpr const char* names[] = {"STAT", "MSTT", "TREE", "ACTI", "FURN", "DOOR", "CONT", "FLOR", "LIGH"};
	static_assert(std::size(names) == static_cast<size_t>(BaseKind::Light) + 1);
	return names[static_cast<size_t>(k)];
}

// MODS entry: a texture set that replaces the textures of one shape (by its 3D name) of the model.
struct AlternateTexture {
	std::string shape;
	int32_t index = 0;        // 3D index: which shape of the model it means when several share the name
	uint32_t textureSet = 0;  // TXST (0: none, or its plugin is not loaded)
};

// TXST: TX00 diffuse, TX01 normal, TX02 environment mask / subsurface, TX03 glow, TX04 height,
// TX05 environment, TX06 multilayer, TX07 backlight / specular. Empty: the slot is not set.
struct TextureSet {
	std::string editorId;
	std::array<std::string, 8> textures;
};

struct BaseObject {
	BaseKind kind{};
	uint32_t flags = 0;
	uint16_t plugin = 0;  // load-order entry of the winning record
	std::string editorId;
	std::string model;
	// MODL of the versions this record overrode, newest first, distinct. Generators (AutoBlend's
	// *_blend, PGPatcher/PGLite dups) give the same shape a new file name; LOD models are named
	// after the original, so the LOD lookup falls back to these names.
	std::vector<std::string> earlierModels;
	std::array<std::string, 4> lod;  // STAT MNAM: LOD models for levels 4, 8, 16, 32
	// STAT DNAM: directional material (MATO) the engine projects onto upward faces (snow, ash, moss).
	uint32_t material = 0;
	// MODL's MODS: texture sets the game puts on some of the model's shapes.
	std::vector<AlternateTexture> alternates;
	// OBND: object bounds (minX, minY, minZ, maxX, maxY, maxZ) in model units.
	std::array<int16_t, 6> bounds{};
	bool hasBounds = false;

	bool hasLodModel() const
	{
		for (auto& m : lod)
			if (!m.empty())
				return true;
		return false;
	}
};

struct Placement {
	uint32_t base = 0;
	std::array<float, 3> pos{};
	std::array<float, 3> rot{};  // radians
	float scale = 1.0f;
	uint32_t flags = 0;
	uint32_t enableParent = 0;
	uint8_t enableParentFlags = 0;  // bit 0: opposite of parent
	// Disabled when the game starts: own flag, or through the enable-parent chain (a parent that
	// starts disabled disables its children; "opposite" children the other way round). Set by build().
	bool startsDisabled = false;
	// Its enable state follows another reference (quest markers like CWWhiterunExtDisableOnly) or
	// is directly targeted by a quest alias / script property, so it can change in game; the player
	// as parent is the exception (always enabled).
	bool switchable = false;
	// True when a QUST forced-reference alias (ALFR) or script property (VMAD) references this ref.
	bool questControlled = false;
	// Topmost enable-parent controller in the chain (0 if none or player) and whether the net
	// parity along the chain is inverted relative to that controller.
	uint32_t rootEnableParent = 0;
	bool rootEnableOpposite = false;

	// In every game, whatever quests have done: what static LOD can show.
	bool alwaysPresent() const;
	// Persistent + IsFullLOD (0x10400, "Neverfade"): Skyrim's engine always keeps the full 3D
	// model loaded and drawn across its own worldspace, so zero-plugin LOD must omit it to avoid
	// overlapping duplicate geometry.
	bool isFullLod() const;
	uint16_t plugin = 0;            // load-order entry of the winning record
	std::array<int, 2> ownerCell{}; // exterior CELL XCLC grid of the winning non-persistent record
	bool hasOwnerCell = false;      // true for non-persistent exterior refs inside a gridded CELL

	std::array<int, 2> cell() const;  // exterior cell grid from position
};

// Pre-override/pre-BOS placement snapshot of a ref that a later plugin or BOS moved (>32 u),
// base-swapped, or deleted: lets child-world twin matching remember vanilla exterior backdrop
// twins even after a road/outskirts mod sinks, moves, or replaces the parent-world copy.
struct ReplacedRef {
	uint32_t base = 0;
	std::array<float, 3> pos{};
};

struct Worldspace {
	std::string editorId;
	uint32_t parent = 0;
	uint16_t parentFlags = 0;
	uint32_t landRecords = 0;
	std::unordered_set<uint32_t> listedLargeRefs;  // WRLD RNAM, union over every plugin (what their authors marked large; lod/MidRing)
	std::unordered_set<uint32_t> largeRefs;  // the engine's large refs: RNAM union over master-flagged plugins, minus refs a non-master plugin overrides
	std::unordered_map<uint32_t, Placement> refs;
	std::vector<ReplacedRef> replacedRefs;
	std::unordered_map<uint64_t, uint32_t> cellLocations;              // (x<<32 | y) -> LCTN FormID (CELL XLCN, for BOS [Forms|Location])
	std::unordered_map<uint64_t, std::vector<uint32_t>> cellRegions;   // (x<<32 | y) -> REGN FormIDs (CELL XCLR, for BOS [Forms|Region])
	std::unordered_set<uint64_t> navmCells;                            // packed (x<<32 | y) cells containing an active (non-deleted) NAVM record
};

// LCTN: location hierarchy (EDID + parent LCTN PNAM), used for BOS location filters.
struct Location {
	std::string editorId;
	uint32_t parent = 0;
};

// WRLD PNAM: what a child worldspace takes from its parent.
inline constexpr uint16_t kParentUseLand = 0x01;
inline constexpr uint16_t kParentUseLod = 0x02;

// MATO: a directional material.
struct MaterialObject {
	std::string editorId;
	std::string model;  // MODL, relative to the meshes folder
	bool singlePass = false;  // DATA +0x2C: single-pass shader (MODL unused)
	bool snowFlag = false;    // DATA +0x30 bit 0 (SSE 52-byte DATA): Snow directional material
};

struct WorldModel {
	std::unordered_map<uint32_t, BaseObject> bases;
	std::unordered_map<uint32_t, MaterialObject> materials;
	std::unordered_map<uint32_t, TextureSet> textureSets;
	std::unordered_map<uint32_t, uint32_t> landTextures;  // LTEX -> its TXST (TNAM; 0: none)
	std::unordered_map<uint32_t, Location> locations;
	std::unordered_map<uint32_t, std::string> regions;  // REGN FormID -> EDID (for BOS [Forms|Region])
	std::unordered_map<uint32_t, Worldspace> worlds;
	// The IDs above are runtime FormIDs (they follow the load order); these keys do not, for
	// manifests and input hashes.
	esp::FormKeys formKeys;

	const Worldspace* findWorld(std::string_view editorId, uint32_t* idOut = nullptr) const;
	// Worldspaces with this parent (cities like WhiterunWorld). Those that use the parent's LOD
	// are shown through it, so their objects belong in the parent's LOD.
	std::vector<std::pair<uint32_t, const Worldspace*>> children(uint32_t parentId) const;
};

}
