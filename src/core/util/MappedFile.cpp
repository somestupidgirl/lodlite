#include "util/MappedFile.h"
#include "util/Files.h"
#include <Windows.h>
#include <utility>

namespace lodlite {

MappedFile::MappedFile(const std::filesystem::path& path)
{
	const auto lp = winLongPath(path);
	HANDLE f = CreateFileW(lp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (f == INVALID_HANDLE_VALUE)
		return;
	file_ = f;
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(f, &size))
		return;
	size_ = static_cast<size_t>(size.QuadPart);
	if (size_ == 0) {
		ok_ = true;
		return;
	}
	map_ = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
	if (!map_)
		return;
	data_ = static_cast<const uint8_t*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0));
	ok_ = data_ != nullptr;
}

MappedFile::~MappedFile() { close(); }

MappedFile::MappedFile(MappedFile&& o) noexcept { *this = std::move(o); }

MappedFile& MappedFile::operator=(MappedFile&& o) noexcept
{
	if (this != &o) {
		close();
		file_ = std::exchange(o.file_, nullptr);
		map_ = std::exchange(o.map_, nullptr);
		data_ = std::exchange(o.data_, nullptr);
		size_ = std::exchange(o.size_, 0);
		ok_ = std::exchange(o.ok_, false);
	}
	return *this;
}

void MappedFile::close()
{
	if (data_)
		UnmapViewOfFile(data_);
	if (map_)
		CloseHandle(map_);
	if (file_)
		CloseHandle(file_);
	file_ = map_ = nullptr;
	data_ = nullptr;
	size_ = 0;
	ok_ = false;
}

}
