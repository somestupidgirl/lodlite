#pragma once
// Mip alpha scaled to keep the coverage of the top level (alpha-tested textures: leaves and grass
// stay as dense in the distance as up close).
#include <cstddef>
#include <cstdint>
#include <vector>

namespace DirectX { struct Image; }

namespace lodlite::render {

// A tile of an atlas, in pixels of the top level.
struct CoverageRegion {
	uint32_t x = 0, y = 0, width = 0, height = 0;
};

// DirectXTex's ScaleMipMapsAlphaForCoverage on R8G8B8A8_UNORM levels, in place: the same arithmetic
// (DirectXMath calls in the same order, so the same bytes), with the rows split over threads and
// uniform 2x2 blocks (most of an atlas page) looked up. The library's single-threaded pass took
// about 10 s per 4096 page. levels[0] is the reference and is left as it is; throws for another format.
// Same bytes only while neither build uses /arch:AVX or higher (XMVectorSum then adds in another order).
void scaleAlphaForCoverage(const DirectX::Image* levels, size_t count, float alphaRef);

// The same for an atlas, each region (pixels of level 0) keeping its own coverage: with one scale for
// the whole page, dense tiles set it and sparse ones thin out or fill in. Alpha outside is left as is.
void scaleAlphaForCoverage(const DirectX::Image* levels, size_t count, float alphaRef, const std::vector<CoverageRegion>& regions);

}
