#pragma once
// Image files: DDS for the game, PNG for inspection.
#include "AlphaCoverage.h"
#include "Image.h"
#include "LinearImage.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

namespace lodlite::render {

class Gpu;

enum class DdsFormat { RGBA8, BC1, BC3, BC7 };

struct DdsOptions {
	DdsFormat format = DdsFormat::BC7;
	// > 0: mip alpha rescaled so alpha-tested cut-outs keep their coverage at distance
	// (otherwise foliage thins out as mips shrink).
	float coverageAlphaRef = 0;
	// Colour: mips averaged in linear light, the data staying sRGB-encoded as the game samples
	// it. Averaged as stored, bright leaves and dark gaps blend darker and duller than the eye
	// sees them. Off for data such as normal maps.
	bool linearLightMips = false;
	// With coverageAlphaRef: tiles that each keep their own coverage (empty: the image as one).
	std::vector<CoverageRegion> coverageRegions = {};
};

// Full mip chain (box filter, or linear for sizes that are not powers of two). BC7 is
// compressed on the GPU when one is given. Throws on failure. Safe from several threads at once:
// the GPU compress runs one call at a time (Gpu::Impl::contextMutex).
void saveDds(const Image& img, const std::filesystem::path& path, const DdsOptions& options, Gpu* gpu = nullptr);

// The same DDS file as bytes (for replaceFile).
std::vector<uint8_t> encodeDds(const Image& img, const DdsOptions& options, Gpu* gpu = nullptr);

void savePng(const Image& img, const std::filesystem::path& path);

// A DDS (any format) as RGBA8: the top mip, or with atLeast, the smallest mip at least that wide
// and high (cheaper to decode and better filtered than shrinking the top one). nullopt when it
// cannot be decoded.
std::optional<Image> loadDds(const std::vector<uint8_t>& bytes, uint32_t atLeast = 0);

// The same mip as float RGB. color: linear light (sRGB-flagged files are decoded to it, as the GPU
// samples them; others are taken as sRGB-encoded); else as stored / 255 (sRGB-flagged files are
// linear as the GPU reads them).
std::optional<LinearImage> loadDdsLinear(const std::vector<uint8_t>& bytes, uint32_t atLeast, bool color);

// A DDS file's width and height from its header (no decode); nullopt when it is not one.
std::optional<std::array<uint32_t, 2>> ddsSize(const std::vector<uint8_t>& bytes);

// True when bytes start with a DDS header in a format Skyrim SE can load directly (rejects corrupt
// headers, BC6H HDR float formats, and unsupported DX10 planar/video formats).
bool isSkyrimLoadableDds(std::span<const uint8_t> bytes);

// True when a Skyrim-loadable DDS carries an alpha channel with any pixel below threshold (tested on
// the smallest mip >= 64px so 2K/4K files do not decode their top mip). Formats without alpha return
// false immediately; threshold 240 ignores BC7 254/255 quantization noise while catching low-alpha
// specular/height/0 channels that Skyrim's LOD_Objects alpha test (128/255) would discard.
bool ddsHasLowAlpha(std::span<const uint8_t> bytes, uint8_t threshold = 240);

struct DownscaledDds {
	std::vector<uint8_t> bytes;
	bool sliced = false;  // true: fast zero-reencode mip slice; false: decoded and re-encoded (or copied as-is)
};

// Caps a Skyrim-loadable DDS to at most maxSize on each side (preserving aspect ratio).
// When the source already carries a mip level <= maxSize with valid block dimensions, slices
// the existing compressed mip chain directly with zero decode/re-encode. Falls back to decode,
// halve, and BC7 encode only for single-mip or non-sliceable files. nullopt on failure.
std::optional<DownscaledDds> downscaleDdsToMax(const std::vector<uint8_t>& bytes, uint32_t maxSize, Gpu* gpu = nullptr);

// Produces a <= maxSize BC7 DDS with alpha forced to 255 on every pixel (for non-atlased opaque
// LOD shapes whose source texture has low/zero alpha). When rgbLut is given (PBR albedo sources),
// applies the tone LUT to RGB channels before encoding. nullopt on failure.
std::optional<DownscaledDds> makeOpaqueLodDds(const std::vector<uint8_t>& bytes, uint32_t maxSize, Gpu* gpu = nullptr,
	const std::array<uint8_t, 256>* rgbLut = nullptr);

}
