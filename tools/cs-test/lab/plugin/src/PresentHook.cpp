#include "PresentHook.h"

#include <detours/detours.h>
#include <dxgi.h>

#include <atomic>

namespace
{
	using Present_t = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
	constexpr std::size_t kPresentSlot = 8;

	struct Counts
	{
		std::atomic<std::uint64_t> calls{ 0 }, wrong{ 0 };
		std::atomic<std::uint32_t> wrongThread{ 0 };
		std::atomic<std::int32_t> result{ 0 };
	};
	Counts g_counts[2];
	std::atomic<std::uint32_t> g_thread{ 0 };
	std::atomic<std::uint32_t> g_sleep{ 0 };
	Present_t g_slotOriginal = nullptr;
	Present_t g_patchOriginal = nullptr;

	HRESULT Call(Counts& a_counts, Present_t a_original, IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		++a_counts.calls;
		if (const DWORD thread = GetCurrentThreadId(); thread != g_thread.load()) {
			a_counts.wrongThread = thread;
			++a_counts.wrong;
		}
		const HRESULT result = a_original(a_swapChain, a_syncInterval, a_flags);
		a_counts.result = result;
		return result;
	}

	HRESULT WINAPI SlotHook(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		if (const auto sleep = g_sleep.load())
			Sleep(sleep);
		return Call(g_counts[0], g_slotOriginal, a_swapChain, a_syncInterval, a_flags);
	}

	HRESULT WINAPI PatchHook(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		return Call(g_counts[1], g_patchOriginal, a_swapChain, a_syncInterval, a_flags);
	}
}

bool CSTestLab_HookPresent(void* a_swapChain)
{
	if (!a_swapChain || g_slotOriginal)
		return false;
	auto* const slot = *static_cast<void***>(a_swapChain) + kPresentSlot;
	// The function the slot names now is patched, then the slot is replaced, so both hooks are in one chain.
	g_patchOriginal = reinterpret_cast<Present_t>(*slot);
	g_slotOriginal = g_patchOriginal;
	if (DetourTransactionBegin() != NO_ERROR)
		return false;
	DetourUpdateThread(GetCurrentThread());
	if (DetourAttach(reinterpret_cast<void**>(&g_patchOriginal), reinterpret_cast<void*>(&PatchHook)) != NO_ERROR) {
		DetourTransactionAbort();
		return false;
	}
	if (DetourTransactionCommit() != NO_ERROR)
		return false;
	DWORD protection = 0;
	if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection))
		return false;
	InterlockedExchangePointer(slot, reinterpret_cast<void*>(&SlotHook));
	VirtualProtect(slot, sizeof(*slot), protection, &protection);
	return true;
}

void CSTestLab_SleepInPresent(std::uint32_t a_milliseconds)
{
	g_sleep = a_milliseconds;
}

void CSTestLab_ResetPresents(std::uint32_t a_thread)
{
	g_thread = a_thread;
	for (auto& counts : g_counts) {
		counts.calls = 0;
		counts.wrong = 0;
		counts.wrongThread = 0;
	}
}

void CSTestLab_ReadPresents(std::uint32_t a_hook, CSTestLabPresentCounts* a_out)
{
	if (a_hook > 1 || !a_out)
		return;
	const auto& counts = g_counts[a_hook];
	*a_out = { counts.calls.load(), counts.wrong.load(), counts.wrongThread.load(), counts.result.load() };
}
