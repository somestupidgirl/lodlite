#include "ImageIo.h"
#include "GpuImpl.h"
#include "AlphaCoverage.h"
#include "util/Files.h"

#include <DirectXTex.h>
#include <objbase.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <mutex>
#include <print>

namespace lodlite::render {

namespace {
	DirectX::Image view(const Image& img)
	{
		DirectX::Image i{};
		i.width = img.width;
		i.height = img.height;
		i.format = DXGI_FORMAT_R8G8B8A8_UNORM;
		i.rowPitch = size_t(img.width) * 4;
		i.slicePitch = i.rowPitch * img.height;
		i.pixels = const_cast<uint8_t*>(img.rgba.data());
		return i;
	}
}

namespace {
	// Compresses a BC7 mip chain on the GPU; splits large mip levels (> 4M pixels, e.g. 4K/8K
	// atlases) into <= 4M-pixel horizontal strips (multiple of 4 rows) with Flushes between them
	// so slower GPUs/iGPUs never hit Windows' 2-second WDDM TDR (0x887A0005). BC7 blocks are 4x4
	// independent, so strip output is bit-for-bit identical to a full-image dispatch.
	HRESULT compressBc7Gpu(Gpu& gpu, const DirectX::ScratchImage& mips, DirectX::ScratchImage& out)
	{
		using namespace DirectX;
		constexpr size_t kMaxStripPixels = 2048u * 2048u;
		const TexMetadata& meta = mips.GetMetadata();
		ID3D11Device* dev = gpu.impl().device.Get();
		ID3D11DeviceContext* ctx = gpu.impl().context.Get();

		if (meta.width * meta.height <= kMaxStripPixels)
			return Compress(dev, mips.GetImages(), mips.GetImageCount(), meta, DXGI_FORMAT_BC7_UNORM, TEX_COMPRESS_DEFAULT, 1.0f, out);

		HRESULT hr = out.Initialize2D(DXGI_FORMAT_BC7_UNORM, meta.width, meta.height, 1, meta.mipLevels);
		if (FAILED(hr))
			return hr;
		for (size_t m = 0; m < meta.mipLevels; ++m) {
			const DirectX::Image* src = mips.GetImage(m, 0, 0);
			const DirectX::Image* dst = out.GetImage(m, 0, 0);
			if (!src || !dst)
				return E_FAIL;
			if (src->width * src->height <= kMaxStripPixels || src->height <= 4 || (src->height % 4) != 0) {
				ScratchImage mipOut;
				hr = Compress(dev, *src, DXGI_FORMAT_BC7_UNORM, TEX_COMPRESS_DEFAULT, 1.0f, mipOut);
				if (FAILED(hr))
					return hr;
				const DirectX::Image* compressed = mipOut.GetImage(0, 0, 0);
				if (!compressed || compressed->slicePitch != dst->slicePitch)
					return E_FAIL;
				std::memcpy(dst->pixels, compressed->pixels, dst->slicePitch);
			} else {
				const size_t stripH = std::max<size_t>(4, (kMaxStripPixels / std::max<size_t>(src->width, 1)) & ~size_t{3});
				for (size_t y = 0; y < src->height; y += stripH) {
					const size_t h = std::min(stripH, src->height - y);
					DirectX::Image sub = *src;
					sub.height = h;
					sub.pixels = src->pixels + y * src->rowPitch;
					sub.slicePitch = sub.rowPitch * h;
					ScratchImage stripOut;
					hr = Compress(dev, sub, DXGI_FORMAT_BC7_UNORM, TEX_COMPRESS_DEFAULT, 1.0f, stripOut);
					if (FAILED(hr))
						return hr;
					const DirectX::Image* compressed = stripOut.GetImage(0, 0, 0);
					const size_t blockRows = (h + 3) / 4;
					if (!compressed || compressed->rowPitch != dst->rowPitch || compressed->slicePitch < blockRows * dst->rowPitch)
						return E_FAIL;
					std::memcpy(dst->pixels + (y / 4) * dst->rowPitch, compressed->pixels, blockRows * dst->rowPitch);
					ctx->Flush();
				}
			}
		}
		return S_OK;
	}

	// The mip chain in the file's format.
	DirectX::ScratchImage prepareDds(const Image& img, const DdsOptions& options, Gpu* gpu)
	{
		using namespace DirectX;
		const DdsFormat format = options.format;
		const float coverageAlphaRef = options.coverageAlphaRef;
		const bool pow2 = std::has_single_bit(img.width) && std::has_single_bit(img.height);  // the box filter needs it
		TEX_FILTER_FLAGS filter = (pow2 ? TEX_FILTER_BOX : TEX_FILTER_LINEAR) | TEX_FILTER_FORCE_NON_WIC;
		if (options.linearLightMips)
			filter |= TEX_FILTER_SRGB;
		ScratchImage mips;
		check(GenerateMipMaps(view(img), filter, 0, mips), "GenerateMipMaps");
		if (coverageAlphaRef > 0 && options.coverageRegions.empty())
			scaleAlphaForCoverage(mips.GetImages(), mips.GetImageCount(), coverageAlphaRef);
		else if (coverageAlphaRef > 0)
			scaleAlphaForCoverage(mips.GetImages(), mips.GetImageCount(), coverageAlphaRef, options.coverageRegions);
		if (format == DdsFormat::RGBA8)
			return mips;
		ScratchImage out;
		{
			const DXGI_FORMAT f = format == DdsFormat::BC1 ? DXGI_FORMAT_BC1_UNORM : format == DdsFormat::BC3 ? DXGI_FORMAT_BC3_UNORM : DXGI_FORMAT_BC7_UNORM;
			bool done = false;
			if (format == DdsFormat::BC7 && gpu && !gpu->impl().isSoftware && !gpu->impl().gpuCompressFailed.load(std::memory_order_relaxed)) {
				std::lock_guard lock(gpu->impl().contextMutex);
				if (!gpu->impl().gpuCompressFailed.load(std::memory_order_relaxed)) {
					const HRESULT hr = compressBc7Gpu(*gpu, mips, out);
					if (SUCCEEDED(hr)) {
						done = true;
					} else {
						const HRESULT reason = gpu->impl().device->GetDeviceRemovedReason();
						if (!gpu->impl().gpuCompressFailed.exchange(true)) {
							std::println("GPU BC7 compression failed (0x{:08X}, device reason 0x{:08X}) on {}; falling back to CPU BC7",
								static_cast<uint32_t>(hr), static_cast<uint32_t>(reason), gpu->adapterName());
						}
						out.Release();
					}
				}
			}
			if (!done) {
				const TEX_COMPRESS_FLAGS cpuFlags = format == DdsFormat::BC7
					? (TEX_COMPRESS_BC7_QUICK | TEX_COMPRESS_PARALLEL)
					: TEX_COMPRESS_PARALLEL;
				check(Compress(mips.GetImages(), mips.GetImageCount(), mips.GetMetadata(), f, cpuFlags, TEX_THRESHOLD_DEFAULT, out),
					"Compress");
			}
		}
		return out;
	}
}

void saveDds(const Image& img, const std::filesystem::path& path, const DdsOptions& options, Gpu* gpu)
{
	const DirectX::ScratchImage s = prepareDds(img, options, gpu);
	const auto lp = winLongPath(path);
	std::filesystem::create_directories(lp.parent_path());
	check(DirectX::SaveToDDSFile(s.GetImages(), s.GetImageCount(), s.GetMetadata(), DirectX::DDS_FLAGS_NONE, lp.c_str()), "SaveToDDSFile");
}

std::vector<uint8_t> encodeDds(const Image& img, const DdsOptions& options, Gpu* gpu)
{
	const DirectX::ScratchImage s = prepareDds(img, options, gpu);
	DirectX::Blob blob;
	check(DirectX::SaveToDDSMemory(s.GetImages(), s.GetImageCount(), s.GetMetadata(), DirectX::DDS_FLAGS_NONE, blob), "SaveToDDSMemory");
	const auto* p = static_cast<const uint8_t*>(blob.GetBufferPointer());
	return {p, p + blob.GetBufferSize()};
}

std::optional<Image> loadDds(const std::vector<uint8_t>& bytes, uint32_t atLeast)
{
	using namespace DirectX;
	TexMetadata meta;
	ScratchImage img, rgba;
	if (FAILED(LoadFromDDSMemory(bytes.data(), bytes.size(), DDS_FLAGS_NONE, &meta, img)))
		return std::nullopt;
	size_t level = 0;
	if (atLeast)
		for (size_t l = meta.mipLevels; l-- > 1;)  // smallest first
			if (const DirectX::Image* m = img.GetImage(l, 0, 0); m && m->width >= atLeast && m->height >= atLeast) {
				level = l;
				break;
			}
	const DirectX::Image* top = img.GetImage(level, 0, 0);
	if (IsCompressed(meta.format)) {
		if (FAILED(Decompress(*top, DXGI_FORMAT_R8G8B8A8_UNORM, rgba)))
			return std::nullopt;
	} else if (meta.format != DXGI_FORMAT_R8G8B8A8_UNORM) {
		if (FAILED(Convert(*top, DXGI_FORMAT_R8G8B8A8_UNORM, TEX_FILTER_DEFAULT | TEX_FILTER_FORCE_NON_WIC, TEX_THRESHOLD_DEFAULT, rgba)))
			return std::nullopt;
	} else if (FAILED(rgba.InitializeFromImage(*top)))
		return std::nullopt;
	const DirectX::Image* r = rgba.GetImage(0, 0, 0);
	Image out(static_cast<uint32_t>(r->width), static_cast<uint32_t>(r->height));
	for (size_t y = 0; y < r->height; ++y)
		std::memcpy(out.at(0, static_cast<uint32_t>(y)), r->pixels + y * r->rowPitch, r->width * 4);
	return out;
}

std::optional<LinearImage> loadDdsLinear(const std::vector<uint8_t>& bytes, uint32_t atLeast, bool color)
{
	using namespace DirectX;
	TexMetadata meta;
	ScratchImage img, rgba;
	if (FAILED(LoadFromDDSMemory(bytes.data(), bytes.size(), DDS_FLAGS_NONE, &meta, img)))
		return std::nullopt;
	size_t level = 0;
	if (atLeast)
		for (size_t l = meta.mipLevels; l-- > 1;)  // smallest first
			if (const DirectX::Image* m = img.GetImage(l, 0, 0); m && m->width >= atLeast && m->height >= atLeast) {
				level = l;
				break;
			}
	const DirectX::Image* top = img.GetImage(level, 0, 0);
	constexpr DXGI_FORMAT kFloat = DXGI_FORMAT_R32G32B32A32_FLOAT;
	if (IsCompressed(meta.format)) {
		if (FAILED(Decompress(*top, kFloat, rgba)))
			return std::nullopt;
	} else if (meta.format != kFloat) {
		if (FAILED(Convert(*top, kFloat, TEX_FILTER_DEFAULT | TEX_FILTER_FORCE_NON_WIC, TEX_THRESHOLD_DEFAULT, rgba)))
			return std::nullopt;
	} else if (FAILED(rgba.InitializeFromImage(*top)))
		return std::nullopt;
	const bool encoded = color && !IsSRGB(meta.format);  // sRGB values in a plain format
	const DirectX::Image* r = rgba.GetImage(0, 0, 0);
	LinearImage out{static_cast<uint32_t>(r->width), static_cast<uint32_t>(r->height), {}};
	out.pixels.resize(size_t(out.width) * out.height);
	for (size_t y = 0; y < r->height; ++y) {
		const auto* row = reinterpret_cast<const float*>(r->pixels + y * r->rowPitch);
		for (size_t x = 0; x < r->width; ++x)
			for (size_t c = 0; c < 3; ++c) {
				const float v = std::clamp(row[x * 4 + c], 0.0f, 1.0f);
				out.pixels[y * r->width + x][c] = encoded ? srgbToLinear(v) : v;
			}
	}
	return out;
}

void savePng(const Image& img, const std::filesystem::path& path)
{
	(void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // WIC; S_FALSE / mode mismatch are fine
	const auto lp = winLongPath(path);
	std::filesystem::create_directories(lp.parent_path());
	check(DirectX::SaveToWICFile(view(img), DirectX::WIC_FLAGS_NONE, DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), lp.c_str()), "SaveToWICFile");
}

std::optional<std::array<uint32_t, 2>> ddsSize(const std::vector<uint8_t>& b)
{
	if (b.size() < 128 || std::memcmp(b.data(), "DDS ", 4) != 0)
		return std::nullopt;
	uint32_t h = 0, w = 0;
	std::memcpy(&h, b.data() + 12, 4);
	std::memcpy(&w, b.data() + 16, 4);
	if (!w || !h)
		return std::nullopt;
	return std::array{w, h};
}

bool isSkyrimLoadableDds(std::span<const uint8_t> b)
{
	if (b.size() < 128 || std::memcmp(b.data(), "DDS ", 4) != 0)
		return false;
	uint32_t h = 0, w = 0, pfFlags = 0, fourCC = 0;
	std::memcpy(&h, b.data() + 12, 4);
	std::memcpy(&w, b.data() + 16, 4);
	std::memcpy(&pfFlags, b.data() + 80, 4);
	std::memcpy(&fourCC, b.data() + 84, 4);
	if (!w || !h)
		return false;
	if ((pfFlags & 0x4u) && fourCC == 0x30315844u) {  // DDPF_FOURCC + "DX10"
		if (b.size() < 148)
			return false;
		uint32_t dxgiFormat = 0;
		std::memcpy(&dxgiFormat, b.data() + 128, 4);
		// Reject DXGI_FORMAT_UNKNOWN (0), BC6H HDR (94-96), and planar/video formats (>= 100).
		if (dxgiFormat == 0 || (dxgiFormat >= 94 && dxgiFormat <= 96) || dxgiFormat >= 100)
			return false;
	}
	return true;
}

bool ddsHasLowAlpha(std::span<const uint8_t> bytes, uint8_t threshold)
{
	using namespace DirectX;
	if (!isSkyrimLoadableDds(bytes))
		return false;
	TexMetadata meta;
	ScratchImage img, rgba;
	if (FAILED(LoadFromDDSMemory(bytes.data(), bytes.size(), DDS_FLAGS_NONE, &meta, img)))
		return false;
	if (!HasAlpha(meta.format))
		return false;
	size_t level = 0;
	for (size_t l = meta.mipLevels; l-- > 1;)
		if (const DirectX::Image* m = img.GetImage(l, 0, 0); m && m->width >= 64 && m->height >= 64) {
			level = l;
			break;
		}
	const DirectX::Image* top = img.GetImage(level, 0, 0);
	if (!top)
		return false;
	const DirectX::Image* r = nullptr;
	if (IsCompressed(meta.format)) {
		if (FAILED(Decompress(*top, DXGI_FORMAT_R8G8B8A8_UNORM, rgba)))
			return false;
		r = rgba.GetImage(0, 0, 0);
	} else if (meta.format != DXGI_FORMAT_R8G8B8A8_UNORM) {
		if (FAILED(Convert(*top, DXGI_FORMAT_R8G8B8A8_UNORM, TEX_FILTER_DEFAULT | TEX_FILTER_FORCE_NON_WIC, TEX_THRESHOLD_DEFAULT, rgba)))
			return false;
		r = rgba.GetImage(0, 0, 0);
	} else {
		r = top;
	}
	if (!r)
		return false;
	for (size_t y = 0; y < r->height; ++y) {
		const uint8_t* row = r->pixels + y * r->rowPitch;
		for (size_t x = 0; x < r->width; ++x)
			if (row[x * 4 + 3] < threshold)
				return true;
	}
	return false;
}

std::optional<DownscaledDds> downscaleDdsToMax(const std::vector<uint8_t>& bytes, uint32_t maxSize, Gpu* gpu)
{
	using namespace DirectX;
	if (!maxSize || !isSkyrimLoadableDds(bytes))
		return std::nullopt;
	TexMetadata meta;
	ScratchImage img;
	if (FAILED(LoadFromDDSMemory(bytes.data(), bytes.size(), DDS_FLAGS_NONE, &meta, img)))
		return std::nullopt;
	if (meta.width <= maxSize && meta.height <= maxSize)
		return DownscaledDds{bytes, false};

	// Fast zero-reencode path: drop top mips of a standard 2D mipmapped texture directly.
	if (meta.dimension == TEX_DIMENSION_TEXTURE2D && meta.arraySize == 1 && !meta.IsCubemap() &&
		meta.mipLevels > 1 && img.GetImageCount() == meta.mipLevels) {
		const bool compressed = IsCompressed(meta.format);
		for (size_t l = 1; l < meta.mipLevels; ++l) {
			const DirectX::Image* m = img.GetImage(l, 0, 0);
			if (!m || m->width > maxSize || m->height > maxSize)
				continue;
			if (compressed && (m->width < 4 || m->height < 4 || (m->width % 4) != 0 || (m->height % 4) != 0))
				break;
			if (m != img.GetImages() + l)
				break;
			TexMetadata sub = meta;
			sub.width = m->width;
			sub.height = m->height;
			sub.mipLevels = meta.mipLevels - l;
			Blob blob;
			if (SUCCEEDED(SaveToDDSMemory(img.GetImages() + l, sub.mipLevels, sub, DDS_FLAGS_NONE, blob))) {
				const auto* p = static_cast<const uint8_t*>(blob.GetBufferPointer());
				return DownscaledDds{{p, p + blob.GetBufferSize()}, true};
			}
			break;
		}
	}

	// Fallback for single-mip or non-sliceable DDS files: decode, halve, and re-encode.
	auto decoded = loadDds(bytes, maxSize);
	if (!decoded)
		return std::nullopt;
	while (decoded->width > maxSize || decoded->height > maxSize)
		*decoded = halve(*decoded);
	return DownscaledDds{encodeDds(*decoded, {DdsFormat::BC7, 0.0f, IsSRGB(meta.format)}, gpu), false};
}

std::optional<DownscaledDds> makeOpaqueLodDds(const std::vector<uint8_t>& bytes, uint32_t maxSize, Gpu* gpu,
	const std::array<uint8_t, 256>* rgbLut)
{
	if (!maxSize || !isSkyrimLoadableDds(bytes))
		return std::nullopt;
	auto decoded = loadDds(bytes, maxSize);
	if (!decoded)
		return std::nullopt;
	while (decoded->width > maxSize || decoded->height > maxSize)
		*decoded = halve(*decoded);
	for (size_t k = 0; k < decoded->rgba.size(); k += 4) {
		if (rgbLut)
			for (int c = 0; c < 3; ++c)
				decoded->rgba[k + c] = (*rgbLut)[decoded->rgba[k + c]];
		decoded->rgba[k + 3] = 255;
	}
	return DownscaledDds{encodeDds(*decoded, {DdsFormat::BC7}, gpu), false};
}

}
