#pragma once

#include <Windows.h>
#include <cwctype>
#include <filesystem>
#include <string>

namespace Util
{
	/**
	 * @brief A path's identity on a case-insensitive Windows volume.
	 *
	 * Normalizes separators like FixFilePath, then upper-cases with the invariant, non-linguistic mapping
	 * the file system uses, so names that differ only in case (non-ASCII letters included) share a key.
	 */
	inline std::wstring FileSystemPathKey(const std::filesystem::path& a_path)
	{
		std::wstring key = a_path.lexically_normal().generic_wstring();
		if (key.empty())
			return key;
		const auto map = [&](wchar_t* a_dest, int a_size) {
			return LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, key.data(), static_cast<int>(key.size()), a_dest, a_size, nullptr, nullptr, 0);
		};
		if (const int size = map(nullptr, 0); size > 0) {
			std::wstring mapped(static_cast<size_t>(size), L'\0');
			if (map(mapped.data(), size) == size)
				return mapped;
		}
		for (auto& c : key)
			c = static_cast<wchar_t>(std::towupper(c));
		return key;
	}
}
