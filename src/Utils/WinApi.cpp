#include "WinApi.h"

namespace Util
{
	std::optional<REL::Version> GetDllVersion(const std::wstring& dllPath)
	{
		DWORD handle = 0;
		DWORD size = GetFileVersionInfoSize(dllPath.c_str(), &handle);
		if (size == 0) {
			return std::nullopt;
		}

		std::vector<BYTE> buffer(size);
		if (!GetFileVersionInfo(dllPath.c_str(), handle, size, buffer.data())) {
			return std::nullopt;
		}

		VS_FIXEDFILEINFO* fileInfo = nullptr;
		UINT fileInfoSize = 0;
		if (!VerQueryValue(buffer.data(), L"\\", reinterpret_cast<void**>(&fileInfo), &fileInfoSize)) {
			return std::nullopt;
		}

		if (fileInfoSize == sizeof(VS_FIXEDFILEINFO)) {
			return REL::Version(HIWORD(fileInfo->dwFileVersionMS), LOWORD(fileInfo->dwFileVersionMS), HIWORD(fileInfo->dwFileVersionLS), LOWORD(fileInfo->dwFileVersionLS));
		}

		return std::nullopt;
	}

	std::string GetDllProductName(const std::wstring& dllPath)
	{
		DWORD handle = 0;
		const DWORD size = GetFileVersionInfoSizeW(dllPath.c_str(), &handle);
		std::vector<BYTE> buffer(size);
		if (size == 0 || !GetFileVersionInfoW(dllPath.c_str(), 0, size, buffer.data()))
			return {};
		// The strings are stored once per language and code page; the first one listed is the file's own.
		struct Translation
		{
			WORD language;
			WORD codePage;
		};
		Translation* translation = nullptr;
		UINT length = 0;
		if (!VerQueryValueW(buffer.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &length) || length < sizeof(Translation))
			return {};
		const auto key = std::format(L"\\StringFileInfo\\{:04x}{:04x}\\ProductName", translation->language, translation->codePage);
		wchar_t* name = nullptr;
		if (!VerQueryValueW(buffer.data(), key.c_str(), reinterpret_cast<void**>(&name), &length) || length == 0)
			return {};
		return stl::utf16_to_utf8(std::wstring_view(name, wcsnlen(name, length))).value_or(std::string());
	}
}  // namespace Util
