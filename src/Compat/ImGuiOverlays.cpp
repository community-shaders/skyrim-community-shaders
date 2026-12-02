#include "Compat/ImGuiOverlays.h"

#include "Compat/Compat.h"

#include <Windows.h>

#include <array>
#include <atomic>

namespace Compat::ImGuiOverlays
{
	namespace
	{
		constexpr std::array kOverlays{ Mod::Flick, Mod::DetectionMeter, Mod::DMenu };
		std::array<std::atomic_flag, kOverlays.size()> g_logged{};
	}

	bool RefuseNativeSwapChainDesc(const void* a_caller)
	{
		if (!a_caller)
			return false;
		HMODULE caller = nullptr;
		if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_caller), &caller))
			return false;
		for (std::size_t i = 0; i < kOverlays.size(); ++i) {
			const Mod mod = kOverlays[i];
			if (!IsLoaded(mod) || caller != ::GetModuleHandleW(Dll(mod).data()))
				continue;
			if (!g_logged[i].test_and_set())
				logger::info("[Compat] {}: native mode refuses it the swap chain's description, so it leaves its ImGui uninitialised and draws nothing (native has no D3D11 draws for it)", Name(mod));
			return true;
		}
		return false;
	}
}
