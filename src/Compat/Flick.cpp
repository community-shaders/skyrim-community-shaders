#include "Compat/Flick.h"

#include "Compat/Compat.h"

#include <Windows.h>

#include <atomic>

namespace Compat::Flick
{
	bool RefuseNativeSwapChainDesc(const void* a_caller)
	{
		if (!a_caller || !IsLoaded(Mod::Flick))
			return false;
		HMODULE caller = nullptr;
		if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_caller), &caller) ||
			caller != ::GetModuleHandleW(Dll(Mod::Flick).data()))
			return false;
		static std::atomic_flag logged;
		if (!logged.test_and_set())
			logger::info("[Compat] FLICK: native mode refuses it the swap chain's description, so it leaves its ImGui uninitialised and draws nothing (its draws would fail and its next ImGui frame would crash)");
		return true;
	}
}
