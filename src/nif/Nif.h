#pragma once
// NIF access for lodlite. The only module that sees nifly (compiled as C++17,
// nifly's headers do not build under C++20+ rules); everything else uses these
// plain types, so the library behind them can be replaced.
#include <array>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace lodlite::nif {

struct Material {
	// Shader block type. Only Lighting is solid, lit geometry; effects (FX planes, glows),
	// water and sky shapes are not what object LOD stands in for.
	enum class Shader : uint8_t { None, Lighting, Effect, Water, Sky, Other };
	Shader shader = Shader::None;
	std::array<std::string, 9> textures;  // BSShaderTextureSet slots (0 diffuse, 1 normal, 2 glow/skin, ...)
	uint32_t shaderType = 0;
	uint32_t flags1 = 0, flags2 = 0;      // SLSF1 / SLSF2
	bool hasAlpha = false;
	uint16_t alphaFlags = 0;
	uint8_t alphaThreshold = 128;
	std::array<float, 2> uvOffset{0, 0}, uvScale{1, 1};
	std::array<float, 3> emissive{0, 0, 0}, specular{1, 1, 1};
	float emissiveMult = 1, glossiness = 1, specularStrength = 1, alpha = 1;
	float softLighting = 0, rimPower = 0;  // lighting effects 1 / 2 of Soft_ and Rim_Lighting; not in key(): object LOD has neither but for passthru shapes, which group by them on their own

	// What Community Shaders' True PBR reads from the shape besides its textures (it reuses vanilla
	// fields for them). Set when the diffuse is a PBR texture.
	struct Pbr {
		float roughnessScale = 1, specularLevel = 0.04f;
		bool subsurface = false;  // light shines through (slot 7: its colour, alpha = thickness)
		std::array<float, 3> subsurfaceColor{1, 1, 1};
		float subsurfaceOpacity = 1;
	};
	Pbr pbr;

	// Identity for merging shapes that can share one draw.
	std::string key() const;
};

// Community Shaders True PBR textures live under textures\pbr\ (their own folder, so stock
// shaders never pick them up); PBR albedo is sRGB-flagged linear colour.
inline bool isPbrTexture(const std::string& path)
{
	std::string p = path.substr(0, 13);
	for (auto& c : p) c = c == '/' ? '\\' : static_cast<char>(tolower(static_cast<unsigned char>(c)));
	return p.compare(0, 13, "textures\\pbr\\") == 0 || p.compare(0, 4, "pbr\\") == 0;
}

struct Mesh {
	std::string name;
	Material material;
	std::vector<std::array<float, 3>> positions;  // model space (node transforms applied)
	std::vector<std::array<float, 3>> normals;    // may be empty
	std::vector<std::array<float, 2>> uvs;        // may be empty
	std::vector<std::array<float, 4>> colors;     // may be empty
	std::vector<std::array<uint32_t, 3>> triangles;
};

// One shape of an object-LOD chunk (.bto), in world units. The writer stores it the
// engine's way: shape translation = chunk corner, scale = level, vertices (world - corner) / level.
struct LodShape {
	std::string name;  // obj, objpassthru, ... ("-LargeRef" appended by the writer)
	std::string diffuse, normal;
	std::string glow;  // slot 2: soft / rim light mask (empty: none)
	uint32_t flags1 = 0, flags2 = 0;
	float softLighting = 0.3f, rimPower = 2.0f;  // BSLightingShaderProperty lighting effects 1 / 2 (nifly defaults)
	uint32_t clampMode = 3;                      // 3 = WRAP_S_WRAP_T, 0 = CLAMP_S_CLAMP_T (atlases)
	bool noSpecular = false;                     // true: zero specular/emissive (tree billboards)
	bool largeRef = false;
	std::vector<std::array<float, 3>> positions, normals;
	std::vector<std::array<float, 2>> uvs;
	std::vector<std::array<float, 4>> colors;
	std::vector<std::array<uint32_t, 3>> triangles;
	std::vector<uint8_t> segments;  // per triangle: the chunk segment (cell) it belongs to
	// World units the drawn geometry reaches past the vertices: impostor quads keep all four
	// vertices at the object's centre and the shader expands them, so the culling box and the
	// shape's bounding sphere grow by this much.
	float boundsPad = 0;
};

// SSE BSTriShape stores vertex and triangle counts as 16-bit fields.
inline constexpr size_t kMaxShapeVertices = 65535;
inline constexpr size_t kMaxShapeTriangles = 65535;

// True when a shape can take this many more vertices and triangles.
inline bool shapeHasRoom(const LodShape& s, size_t vertices, size_t triangles)
{
	return s.positions.size() + vertices <= kMaxShapeVertices && s.triangles.size() + triangles <= kMaxShapeTriangles;
}

// scale: shape scale; vertices are stored as (world - corner) / scale (the engine uses the
// chunk's level: 4, 8, 16, so every level spans 0..4096 in shape space).
// segmentCount: segments per shape (16 at level 4, one per cell, which the engine hides
// once that cell is loaded; 1 above). The writer orders triangles by segment.
// Throws std::length_error for a shape over kMaxShapeVertices / kMaxShapeTriangles.
std::vector<uint8_t> writeObjectLod(const std::vector<LodShape>& shapes, const std::array<float, 3>& chunkCorner, float scale, uint32_t segmentCount);

// A plain static model (NiNode, BSTriShape with tangents, full precision) from LOD shapes in
// world units, stored relative to origin. Shapes named *passthru get alpha testing. LOD-only
// shader flags are cleared: the engine draws it as an ordinary object.
std::vector<uint8_t> writeStaticModel(const std::vector<LodShape>& shapes, const std::array<float, 3>& origin, const std::string& rootName);

// A terrain LOD tile (.btr), positions in world units relative to the node corner (the engine places
// the tile; shapes keep translation 0). Stored as xLODGen and the engine's own tiles are:
// BSMultiBoundNode 'chunk' > BSTriShape 'land' (half precision position + UV, shape scale = level,
// LOD landscape shader type 18 with diffuse + normal) and BSMultiBoundNode 'WATER' > one shape per
// water height, position only, no shader (the engine gives it the world's water).
struct TerrainLodWater {
	std::vector<std::array<float, 3>> positions;
	std::vector<std::array<uint32_t, 3>> triangles;
	std::vector<uint32_t> segments;  // per triangle: its cell (x * level + y), which the engine hides once loaded; empty: a BSTriShape, no segments
};
struct TerrainLod {
	std::vector<std::array<float, 3>> positions;
	std::vector<std::array<float, 2>> uvs;
	std::vector<std::array<uint32_t, 3>> triangles;
	std::string diffuse, normal;
	std::vector<TerrainLodWater> water;
	float scale = 1;  // shape scale: the node's level
};

// Throws std::length_error for a shape over kMaxShapeVertices / kMaxShapeTriangles.
std::vector<uint8_t> writeTerrainLod(const TerrainLod& tile);

// Structure of a terrain LOD tile, one sorted line per shape plus the root (block type, name, parent
// node and its culling, scale, translation, vertex format, shader, textures, whether water segments
// follow the cells), without vertex data and bounds: what two generators' tiles must share. nullopt
// when it cannot be parsed.
std::optional<std::vector<std::string>> terrainLodStructure(const std::vector<uint8_t>& bytes);

// Visible shapes of a NIF: not hidden (flag), not under an EditorMarker node and not under
// an inactive NiSwitchNode child, which the engine never draws in game (a NiLODNode keeps the
// child it draws nearest). Skinned shapes come
// in their bind pose. nullopt when it cannot be parsed.
std::optional<std::vector<Mesh>> readMeshes(const std::vector<uint8_t>& bytes);

// A copy of a NIF in which the shapes named "spherenormals" (case-blind; visible, unskinned
// BSTriShapes with normals) have normals pointing from 'centre' to each vertex. 'centre' is in model
// space, as readMeshes gives positions. Tangents are recomputed and all else is kept (controllers,
// shaders). nullopt when the NIF cannot be read or no shape changed. (DynDOLOD's spherenormals,
// for dynamic LOD models, which the runtime draws as shipped.)
std::optional<std::vector<uint8_t>> withSphereNormals(const std::vector<uint8_t>& bytes, const std::array<float, 3>& centre);

// Structure of an object-LOD chunk (.bto) as written: root, the node above each shape, shape
// type, shader, segments. For checks of a build's output (lodlite_cli outstats), not for drawing.
struct ObjectLodShapeInfo {
	std::string name, type, parentType, diffuse;
	uint32_t vertices = 0, triangles = 0;
	uint32_t segments = 0;          // BSSubIndexTriShape segments (SSE layout)
	uint32_t segmentTriangles = 0;  // triangles the segments cover
	bool segmentsInOrder = true;    // each non-empty segment starts where the previous one ended
	bool largeRefData = false;      // BSDistantObjectLargeRefExtraData named DOLRED
	float scale = 1;
	std::array<float, 3> translation{0, 0, 0};
};
struct ObjectLodInfo {
	std::string rootType, rootName;
	std::vector<ObjectLodShapeInfo> shapes;
};
// nullopt when it cannot be parsed.
std::optional<ObjectLodInfo> inspectObjectLod(const std::vector<uint8_t>& bytes);

// Animation, effect, water and glow traits of a NIF (for dynamic/animated LOD classification).
struct NifAnimationInfo {
	bool readable = false;
	bool animated = false;   // BSX animated flag or NiTimeController / NiParticleSystem
	bool hasEffect = false;  // BSEffectShaderProperty or NiParticleSystem
	bool hasWater = false;   // BSWaterShaderProperty
	bool hasGlow = false;    // glowing BSLightingShaderProperty (glow map or emissive > 0)
	float diagonal = 0.0f;   // bounding-box diagonal of visible shapes in model units
};
NifAnimationInfo inspectAnimation(const std::vector<uint8_t>& bytes);

// Human-readable block listing (diagnostics).
std::string dump(const std::vector<uint8_t>& bytes, size_t maxBlocks = 200);

}
