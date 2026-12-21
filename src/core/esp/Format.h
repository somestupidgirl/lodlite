#pragma once
// Skyrim SE plugin (.esm/.esp/.esl) on-disk format constants.
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

namespace lodlite::esp {

using Sig = uint32_t;

consteval Sig sig(const char (&s)[5])
{
	return Sig(uint8_t(s[0])) | Sig(uint8_t(s[1])) << 8 | Sig(uint8_t(s[2])) << 16 | Sig(uint8_t(s[3])) << 24;
}

inline std::string sigStr(Sig s) { return std::string(reinterpret_cast<const char*>(&s), 4); }

template <class T>
T rd(std::span<const uint8_t> d, size_t off)
{
	T v;
	std::memcpy(&v, d.data() + off, sizeof(T));
	return v;
}

// Zero-terminated string field (or fixed buffer) to string_view.
inline std::string_view zstr(std::span<const uint8_t> d)
{
	auto p = reinterpret_cast<const char*>(d.data());
	return {p, strnlen(p, d.size())};
}

constexpr size_t kHeaderSize = 24;  // record and group headers are both 24 bytes in SSE

namespace RecFlag {
	constexpr uint32_t Master = 0x1;          // TES4
	constexpr uint32_t Light = 0x200;         // TES4
	constexpr uint32_t Localized = 0x80;      // TES4: FULL and other text fields are string-table ids
	constexpr uint32_t Deleted = 0x20;
	constexpr uint32_t Persistent = 0x400;    // REFR
	constexpr uint32_t InitiallyDisabled = 0x800;  // REFR
	constexpr uint32_t HasDistantLod = 0x8000;     // STAT
	constexpr uint32_t VisibleWhenDistant = 0x8000;  // REFR
	constexpr uint32_t IsFullLod = 0x10000;        // REFR: with Persistent, always rendered full 3D by engine ("Neverfade")
	constexpr uint32_t Compressed = 0x40000;
}

namespace GroupType {
	constexpr int32_t Top = 0;
	constexpr int32_t WorldChildren = 1;
	constexpr int32_t ExteriorBlock = 4;
	constexpr int32_t ExteriorSubBlock = 5;
	constexpr int32_t CellChildren = 6;
	constexpr int32_t CellPersistent = 8;
	constexpr int32_t CellTemporary = 9;
}

}
