#include "AlphaCoverage.h"

#include <DirectXMath.h>
#include <DirectXPackedVector.h>
#include <DirectXTex.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <stdexcept>
#include <thread>
#include <vector>

namespace lodlite::render {

using namespace DirectX;
using namespace DirectX::PackedVector;

namespace {
	constexpr size_t kN = 8;  // samples per side in each 2x2 block, as DirectXTex
	constexpr float kStoreBias = 0.5f / 255.f;  // DirectXTex's StoreScanline bias for 8-bit channels

	// The weights of the four corners of a block for each of its N x N samples.
	struct Kernel {
		XMVECTOR w[kN * kN];
		Kernel()
		{
			for (size_t sy = 0; sy < kN; ++sy) {
				const float fy = (float(sy) + 0.5f) / float(kN), ify = 1.0f - fy;
				for (size_t sx = 0; sx < kN; ++sx) {
					const float fx = (float(sx) + 0.5f) / float(kN), ifx = 1.0f - fx;
					w[sy * kN + sx] = XMVectorSet(ifx * ify, ifx * fy, fx * ify, fx * fy);
				}
			}
		}
	};

	// Alpha as DirectXTex loads it (the w lane of XMLoadUByteN4), splatted.
	std::array<XMVECTOR, 256> loadedAlpha()
	{
		std::array<XMVECTOR, 256> a{};
		for (int i = 0; i < 256; ++i) {
			const XMUBYTEN4 p{uint8_t(0), uint8_t(0), uint8_t(0), uint8_t(i)};
			a[i] = XMVectorSplatW(XMLoadUByteN4(&p));
		}
		return a;
	}

	// Samples of the block (x, y)-(x+1, y+1) over the reference; DirectXTex's loop, which carries
	// its running sum from one sample into the next.
	unsigned blockCount(XMVECTOR a00, XMVECTOR a01, XMVECTOR a10, XMVECTOR a11, XMVECTOR scale, float ref, const Kernel& k)
	{
		XMVECTOR v1 = XMVectorSaturate(XMVectorMultiply(a00, scale));
		const XMVECTOR v2 = XMVectorSaturate(XMVectorMultiply(a01, scale));
		XMVECTOR v3 = XMVectorSaturate(XMVectorMultiply(a10, scale));
		const XMVECTOR v4 = XMVectorSaturate(XMVectorMultiply(a11, scale));
		v1 = XMVectorMergeXY(v1, v2);
		v3 = XMVectorMergeXY(v3, v4);
		XMVECTOR v = XMVectorPermute<0, 1, 4, 5>(v1, v3);
		unsigned n = 0;
		for (size_t i = 0; i < kN * kN; ++i) {
			v = XMVectorSum(XMVectorMultiply(v, k.w[i]));
			n += XMVectorGetX(v) > ref;
		}
		return n;
	}

	// Rows [0, rows) split over threads (at least 64 rows each; the small mips run here); f(row) for each.
	// threaded false: all here, for callers that already run on many threads.
	template <class F>
	void forRows(size_t rows, bool threaded, F&& f)
	{
		static const size_t cores = std::max(1u, std::thread::hardware_concurrency());
		const size_t threads = std::min(cores, rows / 64);
		if (!threaded || threads < 2) {
			for (size_t y = 0; y < rows; ++y)
				f(y);
			return;
		}
		std::atomic<size_t> next{0};
		std::vector<std::jthread> workers;
		for (size_t i = 0; i < threads; ++i)
			workers.emplace_back([&] {
				for (size_t y; (y = next++) < rows;)
					f(y);
			});
	}

	float coverage(const Image& img, float ref, float alphaScale, const std::array<XMVECTOR, 256>& alpha, const Kernel& k, bool threaded)
	{
		const XMVECTOR scale = XMVectorReplicate(alphaScale);
		std::array<unsigned, 256> uniform{};
		for (int i = 0; i < 256; ++i)
			uniform[i] = blockCount(alpha[i], alpha[i], alpha[i], alpha[i], scale, ref, k);
		std::atomic<size_t> total{0};
		forRows(img.height - 1, threaded, [&](size_t y) {
			const uint8_t* r0 = img.pixels + y * img.rowPitch + 3;
			const uint8_t* r1 = r0 + img.rowPitch;
			size_t n = 0;
			for (size_t x = 0; x + 1 < img.width; ++x) {
				const uint8_t a00 = r0[x * 4], a01 = r1[x * 4], a10 = r0[x * 4 + 4], a11 = r1[x * 4 + 4];
				n += a00 == a01 && a00 == a10 && a00 == a11 ? uniform[a00] : blockCount(alpha[a00], alpha[a01], alpha[a10], alpha[a11], scale, ref, k);
			}
			total += n;
		});
		const float cscale = static_cast<float>((img.width - 1) * (img.height - 1) * kN * kN);
		return cscale > 0.f ? static_cast<float>(total.load()) / cscale : 0.0f;
	}

	// DirectXTex's binary search, 10 steps, ending on the next midpoint as the library does.
	float estimateScale(const Image& img, float ref, float target, const std::array<XMVECTOR, 256>& alpha, const Kernel& k, bool threaded)
	{
		float lo = 0.0f, hi = 4.0f, s = 1.0f;
		for (int i = 0; i < 10; ++i) {
			const float c = coverage(img, ref, s, alpha, k, threaded);
			if (c < target)
				lo = s;
			else if (c > target)
				hi = s;
			else
				break;
			s = (lo + hi) * 0.5f;
		}
		return s;
	}

	// Alpha times scale, through DirectXTex's load and store; the colour channels round-trip.
	void scaleAlpha(const Image& img, float alphaScale, bool threaded)
	{
		std::array<std::array<uint8_t, 256>, 4> lut{};
		const XMVECTOR scale = XMVectorReplicate(alphaScale), bias = XMVectorReplicate(kStoreBias);
		for (int i = 0; i < 256; ++i) {
			const XMUBYTEN4 p{uint8_t(i), uint8_t(i), uint8_t(i), uint8_t(i)};
			const XMVECTOR v = XMLoadUByteN4(&p);
			const XMVECTOR scaled = XMVectorSelect(XMVectorMultiply(XMVectorSplatW(v), scale), v, g_XMSelect1110);
			XMUBYTEN4 o;
			XMStoreUByteN4(&o, XMVectorAdd(scaled, bias));
			lut[0][i] = o.x, lut[1][i] = o.y, lut[2][i] = o.z, lut[3][i] = o.w;
		}
		forRows(img.height, threaded, [&](size_t y) {
			uint8_t* p = img.pixels + y * img.rowPitch;
			for (size_t i = 0; i < img.width * 4; ++i)
				p[i] = lut[i & 3][p[i]];
		});
	}

	void requireRgba8(const Image* levels, size_t count)
	{
		for (size_t l = 0; l < count; ++l)
			if (levels[l].format != DXGI_FORMAT_R8G8B8A8_UNORM)
				throw std::runtime_error("scaleAlphaForCoverage: R8G8B8A8_UNORM only");
	}
}

void scaleAlphaForCoverage(const Image* levels, size_t count, float alphaRef)
{
	if (!count)
		return;
	requireRgba8(levels, count);
	static const Kernel k;
	static const auto alpha = loadedAlpha();
	const float target = coverage(levels[0], alphaRef, 1.0f, alpha, k, true);
	for (size_t l = 1; l < count; ++l)
		scaleAlpha(levels[l], estimateScale(levels[l], alphaRef, target, alpha, k, true), true);
}

void scaleAlphaForCoverage(const Image* levels, size_t count, float alphaRef, const std::vector<CoverageRegion>& regions)
{
	if (!count)
		return;
	requireRgba8(levels, count);
	static const Kernel k;
	static const auto alpha = loadedAlpha();
	// Neighbours share edges at every level (x >> l), so no pixel is scaled twice.
	auto part = [&](const CoverageRegion& r, size_t l) {
		Image img = levels[l];
		const size_t x0 = r.x >> l, y0 = r.y >> l;
		img.width = std::min<size_t>((r.x + r.width) >> l, levels[l].width) - x0;
		img.height = std::min<size_t>((r.y + r.height) >> l, levels[l].height) - y0;
		img.pixels += y0 * img.rowPitch + x0 * 4;
		return img;
	};
	auto run = [&](const CoverageRegion& r) {
		const float target = coverage(part(r, 0), alphaRef, 1.0f, alpha, k, false);
		if (target <= 0)
			return;
		float scale = 1;
		for (size_t l = 1; l < count; ++l) {
			const Image img = part(r, l);
			if (!img.width || !img.height)
				break;
			if (img.width > 1 && img.height > 1)  // too small to measure: the last scale stays
				scale = estimateScale(img, alphaRef, target, alpha, k, false);
			scaleAlpha(img, scale, false);
		}
	};
	std::atomic<size_t> next{0};
	std::vector<std::jthread> workers;
	const size_t threads = std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), regions.size());
	for (size_t i = 0; i < threads; ++i)
		workers.emplace_back([&] {
			for (size_t n; (n = next++) < regions.size();)
				run(regions[n]);
		});
}

}
