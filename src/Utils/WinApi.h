#pragma once

namespace Util
{
	/**
	 * @brief Retrieve the file version of a DLL using the Win32 version-info API.
	 * @param dllPath Absolute path to the DLL file.
	 * @return The parsed version, or std::nullopt if version info is unavailable.
	 */
	std::optional<REL::Version> GetDllVersion(const std::wstring& dllPath);

	/**
	 * @brief The product name in a DLL's version information, which names what a renamed or stand-in DLL really is.
	 * @param dllPath Absolute path to the DLL file.
	 * @return The name as UTF-8, or an empty string when the file has none.
	 */
	std::string GetDllProductName(const std::wstring& dllPath);
}  // namespace Util
