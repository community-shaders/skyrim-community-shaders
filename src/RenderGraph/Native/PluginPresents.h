#pragma once

// Other plugins' hooks on the swap chain's Present. Plugins draw from them and expect the thread that updates the game, once per
// update, but the render thread presents, as often as it renders. So its present goes past their hooks, and the game thread calls
// them at each routed update's end. That call presents nothing and returns the last real present's result; the hooks' draws reach
// the screen through ForeignDraws. A frame drawn by another thread still presents through the hooks.
//
// A hook in the vtable's slot or a private copy of the vtable, or a patch of the function's start, runs before CS's hook: the render
// thread puts its own entry into the slot before its present (Adopt). A patch made before CS's hook runs after it, and the render
// thread passes it by calling native's present itself.

#include <dxgi.h>

#include <cstdint>
#include <string>

namespace RenderGraph::Engine::Native::PluginPresents
{
	using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);

	/** @brief Whether plugins' Present hooks run on the game thread. Any thread. */
	bool On();

	/** @brief Notes a new swap chain's Present as it is without a hook. */
	void NoteMade(IDXGISwapChain* a_swapChain);

	/** @brief Notes whether another plugin already hooked a_present, before CS does. */
	void BeforeHook(std::uintptr_t a_present);

	/** @brief After CS hooked a_present, before any present. A plugin's earlier patch of a_present is reached through a_below. */
	void Install(IDXGISwapChain* a_swapChain, std::uintptr_t a_present, PresentFn a_hook, PresentFn a_below);

	/** @brief Render thread, before Renderer::End: takes hooks set since the last call out of its present. */
	void Adopt();

	/** @brief Game thread, at a routed update's end: calls the plugins' hooks once. */
	void RunAtUpdateEnd();

	/** @brief Whether this thread is in RunAtUpdateEnd. */
	bool Running();

	/** @brief CS's hook, while Running: goes on to the hooks below CS's, or answers for the present. */
	HRESULT Continue(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags);

	/** @brief The swap chain's own Present, while Running: the last real present's result. */
	HRESULT Answer();

	/** @brief Whether this thread's real present must go past the hooks below CS's. */
	bool PassesHooks();

	/** @brief CS's hook, on a real present's entry: keeps its arguments for the plugins' calls. a_caller is its return address. */
	void NoteEntry(UINT a_syncInterval, UINT a_flags, const void* a_caller);

	/** @brief The same for its result. */
	void NoteResult(HRESULT a_result);

	void NotePresent();

	/** @brief Render owner, around a routed render: counts those that don't present exactly once. */
	void BeginRender();
	void EndRender();

	/** @brief Since the start. */
	struct Counts
	{
		std::uint64_t updates = 0;    // that called the hooks
		std::uint64_t answered = 0;   // Present calls by those hooks that reached the swap chain
		std::uint64_t offThread = 0;  // hooks entered on the render thread
		std::uint64_t presents = 0;   // on every thread
		std::uint64_t renders = 0;    // routed ones
		std::uint64_t without = 0;    // renders that presented nothing (a held load)
		std::uint64_t several = 0;    // renders that presented more than once
		std::uint64_t hookUs = 0, hookMaxUs = 0;
	};
	/** @brief Any thread. */
	Counts Totals();

	/** @brief For the snapshot log. Empty without hooks or while not On. */
	std::string TakeStatsLine();
}
