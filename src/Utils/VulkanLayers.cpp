#include "VulkanLayers.h"

namespace Util::VulkanLayers
{
	std::filesystem::path FindImplicitManifest(std::wstring_view a_fileName)
	{
		constexpr const wchar_t* kLayerKey = L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers";
		const std::wstring wanted(a_fileName);
		// A value is named after its manifest's path. The registry allows names of 16383 characters.
		std::vector<wchar_t> valueName(16384);
		for (HKEY hive : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER }) {
			HKEY key = nullptr;
			if (RegOpenKeyExW(hive, kLayerKey, 0, KEY_READ, &key) != ERROR_SUCCESS)
				continue;
			std::filesystem::path found;
			for (DWORD i = 0; found.empty(); ++i) {
				auto nameLen = static_cast<DWORD>(valueName.size());
				if (RegEnumValueW(key, i, valueName.data(), &nameLen, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
					break;
				std::filesystem::path manifest(valueName.data());
				if (_wcsicmp(manifest.filename().c_str(), wanted.c_str()) == 0)
					found = std::move(manifest);
			}
			RegCloseKey(key);
			if (!found.empty())
				return found;
		}
		return {};
	}

	static void SkipBlockedRtssLayerOnce()
	{
		const auto manifest = FindImplicitManifest(L"RTSSVkLayer64.json");
		if (manifest.empty())
			return;

		// The layer holds a named mutex around its instance, device and swap chain calls, the driver's work included, and waits for
		// it without a limit. The name ends in the layer DLL's base address, and Windows maps a DLL at one base in all the processes that
		// have it loaded. So they share one mutex, and one that is stuck in the driver stops every other at vkCreateInstance.
		// The DLL stays loaded, so that the Vulkan loader gets the same base.
		const auto dll = manifest.parent_path() / L"RTSSVkLayer64.dll";
		const HMODULE layer = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!layer)
			return;
		const HANDLE mutex = CreateMutexA(nullptr, FALSE, std::format("RTSSVkLayerMutex_{:016X}", reinterpret_cast<uintptr_t>(layer)).c_str());
		if (!mutex)
			return;

		// Long enough for another game that is only creating its device.
		constexpr DWORD kPatienceMs = 5000;
		const DWORD wait = WaitForSingleObject(mutex, kPatienceMs);
		if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
			ReleaseMutex(mutex);
		} else if (wait == WAIT_TIMEOUT) {
			// The layer's own off switch, from its manifest.
			SetEnvironmentVariableW(L"DISABLE_RTSS_LAYER", L"1");
			logger::warn(
				"[Vulkan] Another program has blocked RivaTuner Statistics Server's Vulkan layer for {} s, so it is off for this session. "
				"Look for a game that no longer responds, such as an earlier SkyrimSE.exe, and end it.",
				kPatienceMs / 1000);
		}
		CloseHandle(mutex);
	}

	void SkipBlockedRtssLayer()
	{
		static std::once_flag s_once;
		std::call_once(s_once, &SkipBlockedRtssLayerOnce);
	}
}  // namespace Util::VulkanLayers
