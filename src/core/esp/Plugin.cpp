#include "esp/Plugin.h"
#include "util/Files.h"
#include "util/Text.h"

#include <zlib.h>

#include <fstream>

namespace lodlite::esp {

std::span<const uint8_t> RecordView::data() const
{
	if (!(flags & RecFlag::Compressed))
		return raw;
	thread_local std::vector<uint8_t> buf;
	if (raw.size() < 4)
		return {};
	const uint32_t size = rd<uint32_t>(raw, 0);
	buf.resize(size);
	uLongf len = size;
	if (uncompress(buf.data(), &len, raw.data() + 4, static_cast<uLong>(raw.size() - 4)) != Z_OK)
		return {};
	return {buf.data(), len};
}

void forEachField(std::span<const uint8_t> d, const std::function<void(Sig, std::span<const uint8_t>)>& fn)
{
	size_t i = 0;
	uint32_t bigSize = 0;
	while (i + 6 <= d.size()) {
		const Sig type = rd<Sig>(d, i);
		uint32_t size = rd<uint16_t>(d, i + 4);
		i += 6;
		if (bigSize) {
			size = bigSize;
			bigSize = 0;
		}
		if (i + size > d.size())
			return;
		if (type == sig("XXXX") && size == 4) {
			bigSize = rd<uint32_t>(d, i);
		} else {
			fn(type, d.subspan(i, size));
		}
		i += size;
	}
}

namespace {
	// The TES4 record alone; empty when unreadable.
	std::vector<uint8_t> readHeaderRecord(const std::filesystem::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		std::vector<uint8_t> b(kHeaderSize);
		if (!in.read(reinterpret_cast<char*>(b.data()), kHeaderSize))
			return {};
		const uint32_t size = rd<uint32_t>(b, 4);
		b.resize(kHeaderSize + size);
		if (!in.read(reinterpret_cast<char*>(b.data() + kHeaderSize), size))
			return {};
		return b;
	}
}

std::optional<Plugin> Plugin::open(const std::filesystem::path& path, std::string name, bool headerOnly)
{
	Plugin p;
	p.name_ = std::move(name);
	std::vector<uint8_t> header;
	std::span<const uint8_t> b;
	if (headerOnly) {
		header = readHeaderRecord(path);
		b = header;
	} else {
		p.file_ = MappedFile(path);
		if (!p.file_.ok())
			return std::nullopt;
		b = p.file_.bytes();
	}
	if (b.size() < kHeaderSize || rd<Sig>(b, 0) != sig("TES4"))
		return std::nullopt;
	const uint32_t size = rd<uint32_t>(b, 4);
	const uint32_t flags = rd<uint32_t>(b, 8);
	if (kHeaderSize + size > b.size())
		return std::nullopt;
	p.master_ = flags & RecFlag::Master;
	p.light_ = flags & RecFlag::Light;
	p.localized_ = flags & RecFlag::Localized;
	const auto ext = lower(pathU8(path.extension()));
	if (ext == ".esl") {
		p.light_ = true;
		p.master_ = true;
	}
	if (ext == ".esm")
		p.master_ = true;
	forEachField(b.subspan(kHeaderSize, size), [&](Sig t, std::span<const uint8_t> f) {
		if (t == sig("MAST"))
			p.masters_.emplace_back(zstr(f));
	});
	p.bodyStart_ = kHeaderSize + size;
	return p;
}

void Plugin::walk(const std::function<bool(Sig)>& topFilter,
	const std::function<void(const RecordView&, const WalkContext&)>& fn) const
{
	auto b = file_.bytes();
	size_t off = bodyStart_;
	while (off + kHeaderSize <= b.size()) {
		const Sig t = rd<Sig>(b, off);
		const uint32_t size = rd<uint32_t>(b, off + 4);
		if (t != sig("GRUP")) {  // stray top-level record: skip it
			off += kHeaderSize + size;
			continue;
		}
		if (size < kHeaderSize || off + size > b.size())
			return;
		const Sig label = rd<Sig>(b, off + 8);
		if (topFilter(label))
			walkGroupBody(off + kHeaderSize, off + size, WalkContext{label, 0, GroupType::Top}, fn);
		off += size;
	}
}

void Plugin::walkGroupBody(size_t begin, size_t end, WalkContext ctx,
	const std::function<void(const RecordView&, const WalkContext&)>& fn) const
{
	auto b = file_.bytes();
	size_t off = begin;
	while (off + kHeaderSize <= end) {
		const Sig t = rd<Sig>(b, off);
		const uint32_t size = rd<uint32_t>(b, off + 4);
		if (t == sig("GRUP")) {
			if (size < kHeaderSize || off + size > end)
				return;
			WalkContext child = ctx;
			child.groupType = rd<int32_t>(b, off + 12);
			if (child.groupType == GroupType::WorldChildren)
				child.world = rd<uint32_t>(b, off + 8);
			else if (child.groupType == GroupType::CellChildren)
				child.cell = rd<uint32_t>(b, off + 8);
			walkGroupBody(off + kHeaderSize, off + size, child, fn);
			off += size;
		} else {
			if (off + kHeaderSize + size > end)
				return;
			fn(RecordView{t, rd<uint32_t>(b, off + 8), rd<uint32_t>(b, off + 12), b.subspan(off + kHeaderSize, size)}, ctx);
			off += kHeaderSize + size;
		}
	}
}

}
