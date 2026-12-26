#pragma once
// Whole-file reads, checked writes, and UTF-8 strings <-> paths (plugin, mod and Data paths are UTF-8 here).
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace lodlite {

inline std::filesystem::path u8path(std::string_view s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }
inline std::string fromU8(const std::u8string& u) { return std::string(reinterpret_cast<const char*>(u.data()), u.size()); }
inline std::string pathU8(const std::filesystem::path& p) { return fromU8(p.u8string()); }

// A Data-relative path under a root folder (an output mod, a mod folder).
inline std::filesystem::path pathBelow(const std::filesystem::path& root, std::string_view dataPath) { return root / u8path(dataPath); }

// Adds Windows' extended-length prefix (\\?\ or \\?\UNC\) when a path approaches MAX_PATH so
// reads, writes, and directory walks work past 260 chars even when LongPathsEnabled is off.
// Zero allocations or syscalls for normal paths (< 248 chars).
inline std::filesystem::path winLongPath(const std::filesystem::path& p)
{
#ifdef _WIN32
	const std::wstring& w = p.native();
	if (w.size() < 248 || w.starts_with(L"\\\\?\\"))
		return p;
	std::error_code ec;
	std::filesystem::path abs = p.is_absolute() ? p : std::filesystem::absolute(p, ec);
	if (ec || abs.empty())
		return p;
	std::wstring s = abs.lexically_normal().native();
	std::replace(s.begin(), s.end(), L'/', L'\\');
	if (s.size() < 248 || s.starts_with(L"\\\\?\\"))
		return p;
	if (s.starts_with(L"\\\\"))
		return std::filesystem::path(L"\\\\?\\UNC\\" + s.substr(2));
	return std::filesystem::path(L"\\\\?\\" + s);
#else
	return p;
#endif
}

// The whole file; nullopt when it cannot be opened.
inline std::optional<std::vector<uint8_t>> readBytes(const std::filesystem::path& p)
{
	std::ifstream in(winLongPath(p), std::ios::binary);
	if (!in)
		return std::nullopt;
	return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
}

// The whole file; empty when it cannot be opened.
inline std::vector<uint8_t> readFile(const std::filesystem::path& p) { return readBytes(p).value_or(std::vector<uint8_t>{}); }

inline std::string readText(const std::filesystem::path& p)
{
	std::ifstream in(winLongPath(p), std::ios::binary);
	return in ? std::string(std::istreambuf_iterator<char>(in), {}) : std::string{};
}

// A file to write: parent folders created. Both throw "cannot write <path>": createFile when it
// cannot be opened, finishFile when what was written did not reach the disk.
inline std::ofstream createFile(const std::filesystem::path& path, bool binary = false)
{
	const auto lp = winLongPath(path);
	if (lp.has_parent_path())
		std::filesystem::create_directories(lp.parent_path());
	std::ofstream f(lp, binary ? std::ios::binary : std::ios::openmode{});
	if (!f)
		throw std::runtime_error("cannot write " + fromU8(path.u8string()));
	return f;
}

inline void finishFile(std::ofstream& f, const std::filesystem::path& path)
{
	f.close();
	if (f.fail())
		throw std::runtime_error("cannot write " + fromU8(path.u8string()));
}

// The whole file from bytes; throws as createFile / finishFile.
inline void writeFile(const std::filesystem::path& path, std::span<const char> bytes)
{
	auto f = createFile(path, true);
	f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	finishFile(f, path);
}

inline void writeFile(const std::filesystem::path& path, std::span<const uint8_t> bytes)
{
	writeFile(path, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

// The whole file, written to <path>.tmp and renamed over path: when the write fails (disk full, the
// file open in the game) the old file stays whole and this throws "cannot write <path>".
inline void replaceFile(const std::filesystem::path& path, std::span<const char> bytes)
{
	const auto lp = winLongPath(path);
	std::filesystem::path tmp = lp;
	tmp += ".tmp";
	std::error_code ec;
	std::string why;
	try {
		writeFile(tmp, bytes);
		std::filesystem::rename(tmp, lp, ec);
		if (!ec)
			return;
		why = " (" + ec.message() + ")";
	} catch (const std::exception&) {
	}
	std::filesystem::remove(tmp, ec);
	throw std::runtime_error("cannot write " + fromU8(path.u8string()) + why);
}

inline void replaceFile(const std::filesystem::path& path, std::span<const uint8_t> bytes)
{
	replaceFile(path, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

// replaceFile for caches: false instead of throwing (the old file, if any, stays whole).
inline bool tryReplaceFile(const std::filesystem::path& path, std::span<const char> bytes) noexcept
{
	try {
		replaceFile(path, bytes);
		return true;
	} catch (...) {
		return false;
	}
}

inline bool tryReplaceFile(const std::filesystem::path& path, std::span<const uint8_t> bytes) noexcept
{
	return tryReplaceFile(path, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

}
