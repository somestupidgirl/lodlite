#include "vfs/Bsa.h"
#include "vfs/AssetSource.h"
#include "util/Files.h"

#include <cstring>
#include <lz4frame.h>
#include <zlib.h>

namespace lodlite::vfs {

namespace {
	template <class T>
	T rd(std::span<const uint8_t> d, size_t off)
	{
		T v;
		std::memcpy(&v, d.data() + off, sizeof(T));
		return v;
	}
	constexpr uint32_t kIncludeDirNames = 0x1, kIncludeFileNames = 0x2, kCompressed = 0x4, kEmbedNames = 0x100;
	constexpr uint32_t kToggleCompressed = 0x40000000;
}

std::optional<Bsa> Bsa::open(const std::filesystem::path& path)
{
	Bsa a;
	a.name_ = pathU8(path.filename());
	a.file_ = MappedFile(path);
	auto b = a.file_.bytes();
	if (!a.file_.ok() || b.size() < 36 || std::memcmp(b.data(), "BSA\0", 4) != 0)
		return std::nullopt;
	a.version_ = rd<uint32_t>(b, 4);
	const uint32_t flags = rd<uint32_t>(b, 12), folders = rd<uint32_t>(b, 16), files = rd<uint32_t>(b, 20);
	const uint32_t folderNamesLen = rd<uint32_t>(b, 24), fileNamesLen = rd<uint32_t>(b, 28);
	if ((a.version_ != 104 && a.version_ != 105) || !(flags & kIncludeDirNames) || !(flags & kIncludeFileNames))
		return std::nullopt;
	a.embedNames_ = flags & kEmbedNames;
	const bool defaultCompressed = flags & kCompressed;
	const size_t folderRecSize = a.version_ == 105 ? 24 : 16;
	if (folders > (b.size() - 36) / folderRecSize || files > b.size() / 16)
		return std::nullopt;

	std::vector<uint32_t> counts(folders);
	size_t off = 36;
	for (uint32_t i = 0; i < folders; ++i, off += folderRecSize)
		counts[i] = rd<uint32_t>(b, off + 8);

	struct Pending {
		std::string folder;
		Entry e;
	};
	std::vector<Pending> pending;
	pending.reserve(files);
	for (uint32_t i = 0; i < folders; ++i) {
		if (off >= b.size())
			return std::nullopt;
		const uint8_t len = b[off];  // includes the terminating zero
		if (1 + size_t(len) > b.size() - off)
			return std::nullopt;
		std::string folder(reinterpret_cast<const char*>(b.data() + off + 1), len ? len - 1 : 0);
		off += 1 + len;
		if (counts[i] > (b.size() - off) / 16)
			return std::nullopt;
		for (uint32_t k = 0; k < counts[i]; ++k, off += 16) {
			uint32_t size = rd<uint32_t>(b, off + 8);
			const bool toggled = size & kToggleCompressed;
			size &= ~(kToggleCompressed | 0x80000000u);
			pending.push_back({folder, {rd<uint32_t>(b, off + 12), size, defaultCompressed != toggled}});
		}
	}
	(void)folderNamesLen;
	size_t nameOff = off;
	const size_t nameEnd = off + fileNamesLen;
	for (auto& p : pending) {
		if (nameOff >= nameEnd || nameEnd > b.size())
			return std::nullopt;
		const char* s = reinterpret_cast<const char*>(b.data() + nameOff);
		const size_t n = strnlen(s, nameEnd - nameOff);
		a.files_.emplace(normalizePath(p.folder + "\\" + std::string(s, n)), p.e);
		nameOff += n + 1;
	}
	return a;
}

std::optional<std::vector<uint8_t>> Bsa::read(const std::string& normalized) const
{
	auto it = files_.find(normalized);
	if (it == files_.end())
		return std::nullopt;
	auto b = file_.bytes();
	size_t off = it->second.offset;
	size_t size = it->second.size;
	if (off > b.size() || size > b.size() - off)
		return std::nullopt;
	if (embedNames_) {
		if (size == 0)
			return std::nullopt;
		const size_t n = 1 + size_t(b[off]);
		if (n > size)
			return std::nullopt;
		off += n;
		size -= n;
	}
	constexpr uint32_t kMaxEntryBytes = 512u * 1024u * 1024u;
	try {
		if (!it->second.compressed)
			return std::vector<uint8_t>(b.begin() + off, b.begin() + off + size);
		if (size < 4)
			return std::nullopt;
		const uint32_t original = rd<uint32_t>(b, off);
		if (original > kMaxEntryBytes)
			return std::nullopt;
		std::vector<uint8_t> out(original);
		const uint8_t* src = b.data() + off + 4;
		const size_t srcSize = size - 4;
		if (version_ == 104) {
			uLongf len = original;
			if (uncompress(out.data(), &len, src, static_cast<uLong>(srcSize)) != Z_OK || len != original)
				return std::nullopt;
			return out;
		}
		LZ4F_dctx* ctx = nullptr;
		if (LZ4F_isError(LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION)))
			return std::nullopt;
		size_t dstSize = original, srcLeft = srcSize;
		const size_t r = LZ4F_decompress(ctx, out.data(), &dstSize, src, &srcLeft, nullptr);
		LZ4F_freeDecompressionContext(ctx);
		if (LZ4F_isError(r) || dstSize != original)
			return std::nullopt;
		return out;
	} catch (const std::bad_alloc&) {
		return std::nullopt;
	}
}

}
