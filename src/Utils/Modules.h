#pragma once

#include <Windows.h>

#include <cstdint>
#include <filesystem>
#include <format>
#include <string>

/** @brief Which loaded module an address lies in, for checks and reports. Any thread. */
namespace Util
{
	/** @brief The module a_address lies in, or null. Takes no reference on it. */
	inline HMODULE ModuleAt(const void* a_address) noexcept
	{
		HMODULE module = nullptr;
		if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module))
			return nullptr;
		return module;
	}
	inline HMODULE ModuleAt(std::uintptr_t a_address) noexcept { return ModuleAt(reinterpret_cast<const void*>(a_address)); }

	/** @brief A module's path as the game's process sees it: under Mod Organizer 2 a path in the virtual Data folder. Empty for null. */
	inline std::wstring ModulePath(HMODULE a_module)
	{
		if (!a_module)
			return {};
		std::wstring path(MAX_PATH, L'\0');
		for (;;) {
			const auto length = ::GetModuleFileNameW(a_module, path.data(), static_cast<DWORD>(path.size()));
			if (length < path.size()) {
				path.resize(length);
				return path;
			}
			path.resize(path.size() * 2);  // it was cut
		}
	}

	/** @brief A module's file name in UTF-8, without its folder, since a path can hold the user's name. Empty for null. */
	inline std::string ModuleFileName(HMODULE a_module)
	{
		const auto file = std::filesystem::path(ModulePath(a_module)).filename().u8string();
		return { file.begin(), file.end() };
	}

	/** @brief "file+0x1234" for an address in a module, else the address. */
	inline std::string ModuleOffset(std::uintptr_t a_address)
	{
		const auto module = ModuleAt(a_address);
		return module ? std::format("{}+{:#x}", ModuleFileName(module), a_address - reinterpret_cast<std::uintptr_t>(module)) : std::format("{:#x}", a_address);
	}
	inline std::string ModuleOffset(const void* a_address) { return ModuleOffset(reinterpret_cast<std::uintptr_t>(a_address)); }
}
