#pragma once

#include <Windows.h>
#include <filesystem>
#include <string>
#include <string_view>

namespace lodlite::util
{
	// Resolves a game-root-relative path (e.g. "Data\\lodlite\\Tamriel.tvdt") against
	// SkyrimSE.exe's directory rather than the process current working directory, so a custom
	// MO2 "Start in" directory cannot prevent lodlite.dll from finding Data\lodlite\* or INI files.
	inline std::filesystem::path GamePath(std::string_view a_rel)
	{
		static const std::filesystem::path gameDir = []() -> std::filesystem::path {
			std::wstring buf(MAX_PATH, L'\0');
			for (;;) {
				const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
				if (n == 0)
					return {};
				if (n < buf.size() - 1) {
					buf.resize(n);
					return std::filesystem::path(buf).parent_path();
				}
				if (buf.size() >= 32768)
					return {};
				buf.resize(buf.size() * 2);
			}
		}();
		const std::filesystem::path rel(a_rel);
		return gameDir.empty() ? rel : (gameDir / rel);
	}
}
