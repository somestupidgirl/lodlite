cmake_minimum_required(VERSION 3.24)
project(LodLite VERSION 0.8.6 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)

find_package(ZLIB REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(nifly CONFIG REQUIRED)
find_package(directxtex CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

# Core: no game or CommonLib dependency, so the CLI and the SKSE plugin share it.
add_library(lodlite_core STATIC
	src/core/util/MappedFile.cpp
	src/core/esp/Plugin.cpp
	src/core/esp/LoadOrder.cpp
	src/core/esp/FormKeys.cpp
	src/core/world/Builder.cpp
	src/core/world/Terrain.cpp
	src/core/world/TerrainLayers.cpp
	src/core/world/LandWalk.cpp
	src/core/world/Occlusion.cpp
	src/core/vfs/Mo2Instance.cpp
	src/core/vfs/Bsa.cpp
	src/core/vfs/Mo2Assets.cpp)
target_include_directories(lodlite_core PUBLIC src/core)
target_compile_definitions(lodlite_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(lodlite_core PUBLIC /W4 /permissive- /utf-8)
target_link_libraries(lodlite_core PUBLIC ZLIB::ZLIB lz4::lz4)

# NIF access: the only module that sees nifly (GPL-3.0). C++17: nifly's headers
# do not compile under C++20 comparison rules.
add_library(lodlite_nif STATIC src/nif/NifRead.cpp src/nif/NifTerrain.cpp)
set_target_properties(lodlite_nif PROPERTIES CXX_STANDARD 17)
target_include_directories(lodlite_nif PUBLIC src/nif)
target_compile_options(lodlite_nif PRIVATE /W3 /utf-8 /wd4267 /wd4244)
target_link_libraries(lodlite_nif PRIVATE nifly)

# Offline GPU rendering (D3D11): model views for tree billboards and impostors, image
# files. Sees only the plain NIF types, not nifly.
add_library(lodlite_render STATIC src/render/Gpu.cpp src/render/ViewBaker.cpp src/render/GameShading.cpp src/render/CrownShade.cpp src/render/ImageOps.cpp
	src/render/LinearImage.cpp src/render/ImageIo.cpp src/render/AlphaCoverage.cpp)
target_include_directories(lodlite_render PUBLIC src/render PRIVATE src/core)
target_compile_definitions(lodlite_render PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(lodlite_render PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(lodlite_render PUBLIC lodlite_nif PRIVATE Microsoft::DirectXTex d3d11 dxgi d3dcompiler ole32)

# Vendored: meshoptimizer 1.3 (simplifier, remesher) and xatlas (UV unwrap), both MIT.
file(GLOB MESHOPT_SOURCES CONFIGURE_DEPENDS third_party/meshoptimizer/*.cpp)
add_library(meshoptimizer STATIC ${MESHOPT_SOURCES})
target_include_directories(meshoptimizer PUBLIC third_party/meshoptimizer)
add_library(xatlas STATIC third_party/xatlas/xatlas.cpp)
target_include_directories(xatlas PUBLIC third_party/xatlas)

# LOD builders: world model + NIF data -> engine LOD files.
add_library(lodlite_lod STATIC src/lod/AutoLod.cpp src/lod/MeshSimplify.cpp src/lod/ObjectChunk.cpp src/lod/LodModels.cpp src/lod/ModelShapes.cpp src/lod/TreeBillboards.cpp src/lod/TreeCloud.cpp src/lod/TreeLight.cpp
	src/lod/TreeImpostors.cpp src/lod/Impostors.cpp src/lod/ImpostorLod.cpp src/lod/TreeAtlas.cpp src/lod/WorldLod.cpp src/lod/PluginKey.cpp src/lod/LodAudit.cpp src/lod/OracleDiff.cpp src/lod/LodCompare.cpp src/lod/LodMaterials.cpp src/lod/StandIns.cpp src/lod/MidRing.cpp src/lod/DynamicLod.cpp src/lod/BosSwaps.cpp src/lod/LodCover.cpp src/lod/TexGenRules.cpp src/lod/TexGenDerive.cpp
	src/lod/TexGenDerivedRules.cpp src/lod/TexGenTextures.cpp src/lod/ObjectAtlas.cpp src/lod/WorldSelection.cpp src/lod/LodSettings.cpp src/lod/OcclusionTree.cpp src/lod/OcclusionCompute.cpp src/lod/OcclusionFile.cpp src/lod/PbrPatcher.cpp
	src/lod/LodOutput.cpp src/lod/OutputStats.cpp src/lod/TerrainTile.cpp src/lod/TerrainMaterial.cpp src/lod/TerrainBake.cpp src/lod/TerrainLod.cpp src/lod/Seasons.cpp)
target_include_directories(lodlite_lod PUBLIC src/lod)
target_link_libraries(lodlite_lod PUBLIC lodlite_core lodlite_nif lodlite_render PRIVATE nlohmann_json::nlohmann_json meshoptimizer xatlas)

# Offline harness: runs the core against an MO2 instance, outside the game.
add_executable(lodlite_cli
	src/cli/Audit.cpp
	src/cli/Bake.cpp
	src/cli/TreeCheck.cpp
	src/cli/Impostor.cpp
	src/cli/Chunk.cpp
	src/cli/Cli.cpp
	src/cli/Files.cpp
	src/cli/LodCompare.cpp
	src/cli/main.cpp
	src/cli/NifDump.cpp
	src/cli/NifMesh.cpp
	src/cli/Occlusion.cpp
	src/cli/Oracle.cpp
	src/cli/OutStats.cpp
	src/cli/PbrCheck.cpp
	src/cli/Refs.cpp
	src/cli/Rules.cpp
	src/cli/Scan.cpp
	src/cli/Sizes.cpp
	src/cli/TerrainTile.cpp
	src/cli/AltTex.cpp
	src/cli/TopPng.cpp
	src/cli/VcProbe.cpp
	src/cli/World.cpp
	src/cli/WorldInputs.cpp
	src/cli/lodlite_cli.manifest)
target_link_libraries(lodlite_cli PRIVATE lodlite_lod)
target_link_options(lodlite_cli PRIVATE $<$<CONFIG:Release>:/PDBALTPATH:lodlite_cli.pdb>)
