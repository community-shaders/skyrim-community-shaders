#pragma once

#include <Windows.h>

#include <cstdint>

/**
 * @brief A plugin's hooks on the swap chain's Present, for Community Shaders' test command "presenthook". They are in this module, so
 * Community Shaders sees them as another plugin's. The command finds the exports below by name, and nothing is hooked until it calls them.
 *
 * Two hooks go in, as plugins make them: one in the vtable's slot, then one that patches the function the slot names. Each counts its
 * calls and the threads they came on.
 */
struct CSTestLabPresentCounts
{
	std::uint64_t calls = 0;        // since the reset
	std::uint64_t wrong = 0;        // of those, the ones on another thread than the reset named
	std::uint32_t wrongThread = 0;  // the last such thread
	std::int32_t result = 0;        // what the last call's original returned
};

extern "C"
{
	/** @brief Main thread: sets both hooks on a_swapChain, once. False when one failed. */
	__declspec(dllexport) bool CSTestLab_HookPresent(void* a_swapChain);

	/** @brief From now on the vtable's hook sleeps this long in each call. Any thread. */
	__declspec(dllexport) void CSTestLab_SleepInPresent(std::uint32_t a_milliseconds);

	/** @brief Starts the counts again. a_thread is the thread the calls should come on. Main thread. */
	__declspec(dllexport) void CSTestLab_ResetPresents(std::uint32_t a_thread);

	/** @brief The counts of hook a_hook: 0 for the vtable's, 1 for the patch. Any thread. */
	__declspec(dllexport) void CSTestLab_ReadPresents(std::uint32_t a_hook, CSTestLabPresentCounts* a_out);
}
