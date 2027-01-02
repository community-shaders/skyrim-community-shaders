#pragma once

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <Windows.h>

/**
 * @brief Where a file is that a preset names. Presets come from anyone, so a name must not lead out of the preset's folder: opening
 * a network path would contact its host, and a weather file is written when the player saves.
 */
namespace PresetPath
{
	/** @brief Compares names as Windows does, without case. */
	inline bool SamePart(const std::filesystem::path& a_left, const std::filesystem::path& a_right)
	{
		return std::ranges::equal(a_left.wstring(), a_right.wstring(), {}, [](wchar_t c) { return std::towlower(c); }, [](wchar_t c) { return std::towlower(c); });
	}

	/** @brief A preset's text as a path, in the code page of its files. Empty when it isn't text in it: std::filesystem::path would throw. */
	inline std::filesystem::path FromText(std::string_view a_name, unsigned a_codePage = CP_ACP)
	{
		const int size = static_cast<int>(a_name.size());
		std::wstring wide(a_name.size(), L'\0');  // never more characters than bytes
		wide.resize(static_cast<std::size_t>(MultiByteToWideChar(a_codePage, MB_ERR_INVALID_CHARS, a_name.data(), size, wide.data(), size)));
		return wide;
	}

	/**
	 * @brief The file a_name names, seen from a_from, a folder of a_base. Empty when it is not a file below a_base.
	 *
	 * The check reads only the names: under Mod Organizer 2 std::filesystem::canonical answers with the mod's own folder, which would
	 * put a preset's files outside of a_base.
	 */
	inline std::filesystem::path Inside(const std::filesystem::path& a_base, const std::filesystem::path& a_from, std::string_view a_name)
	{
		// Presets write "/name.fxh" for a file of their own folder. Without its slashes a network path is a plain name too.
		const auto start = a_name.find_first_not_of("/\\");
		// A colon follows a drive's letter, or names a second stream of a file.
		if (start == std::string_view::npos || a_name.find(':') != std::string_view::npos)
			return {};
		auto base = a_base.lexically_normal();
		if (!base.has_filename())
			base = base.parent_path();
		const auto name = FromText(a_name.substr(start));
		if (name.empty())
			return {};
		const auto file = (a_from / name).lexically_normal();
		auto part = file.begin();
		for (const auto& expected : base) {
			if (part == file.end() || !SamePart(*part, expected))
				return {};
			++part;
		}
		if (part == file.end())
			return {};
		// Windows drops dots and spaces at the end of a name, so a part of nothing else could still mean the folder above.
		for (; part != file.end(); ++part)
			if (part->wstring().find_first_not_of(L" .") == std::wstring::npos)
				return {};
		return file;
	}

	/**
	 * @brief The name of Inside's file below a_base, for a caller that keeps it and adds it to a_base later. Empty when the file is not
	 * below a_base. Adding a_name itself would be wrong: a name that starts at a root, such as a network path, replaces a_base.
	 */
	inline std::filesystem::path NameInside(const std::filesystem::path& a_base, std::string_view a_name)
	{
		const auto file = Inside(a_base, a_base, a_name);
		return file.empty() ? file : file.lexically_relative(a_base.lexically_normal());
	}

	/** @brief Inside for an include: the first of a_folders that has the file, else a_base, where it may be missing. */
	inline std::filesystem::path FindInside(const std::filesystem::path& a_base, const std::vector<std::filesystem::path>& a_folders, std::string_view a_name)
	{
		for (const auto& folder : a_folders) {
			std::error_code error;
			if (auto file = Inside(a_base, folder, a_name); !file.empty() && std::filesystem::exists(file, error))
				return file;
		}
		return Inside(a_base, a_base, a_name);
	}
}
