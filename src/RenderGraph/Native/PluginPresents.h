#pragma once

// Other plugins' hooks on the swap chain's Present, in native mode.
//
// The engine presents on the thread that updates the game, once per frame. Plugins rely on that: they draw from a Present hook and
// from menu hooks and expect one thread and one order. Native's render thread presents, beside the game's next update and as often
// as it renders. So the render thread's present goes past the plugins' hooks, and the game thread calls them once at each routed
// update's end, after the hooks on Renderer::End (RenderThread::RunPresentHooks). That call ends at CS's own hook: nothing is
// presented, and the plugin gets the last real present's result. The hooks' draws reach the screen through ForeignDraws like any other draw
// of the game thread. The render thread waits for none of this.
//
// A frame drawn by another thread (Main::DrawFrame, a loading screen, lockstep) still presents through the hooks, on that thread.
//
// Hooks come in three kinds:
//   - One in the vtable's slot, or in a private copy of the vtable, is called before CS's hook.
//   - One that patched the start of the function the slot names is called before CS's hook too.
//   - One that patched that function before CS did (at the start of the engine's InitD3D) is called after CS's hook.
// For the first two, the render thread puts an entry of CS's own into the slot before its present (Adopt) and keeps what was there as
// the hook that entry leads to. The third is passed by calling native's present itself.

#include <dxgi.h>

#include <cstdint>
#include <string>

namespace RenderGraph::Engine::Native::PluginPresents
{
	using PresentFn = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);

	/** @brief Whether plugins' Present hooks run on the game thread: native with a render thread, unless CS_NATIVE_PRESENT_HOOKS=0. Any thread. */
	bool On();

	/** @brief Native made a_swapChain, and no plugin has seen it: notes its Present as it is without a hook. */
	void NoteMade(IDXGISwapChain* a_swapChain);

	/** @brief Before CS hooks a_present, the function it takes for the swap chain's Present: notes whether another plugin hooked that already. */
	void BeforeHook(std::uintptr_t a_present);

	/**
	 * @brief After CS hooked a_present: a_hook is CS's hook, and a_below what a plugin's earlier patch of a_present is reached
	 * through. No thread presents yet.
	 */
	void Install(IDXGISwapChain* a_swapChain, std::uintptr_t a_present, PresentFn a_hook, PresentFn a_below);

	/** @brief Render thread, before Renderer::End: takes hooks set since the last call out of its present. */
	void Adopt();

	/** @brief Game thread, a routed update's end: calls the plugins' hooks once. Nothing without one. */
	void RunAtUpdateEnd();

	/** @brief Whether this thread is in RunAtUpdateEnd, so a Present it makes shows nothing. */
	bool Running();

	/** @brief CS's hook, while Running: goes on to the hooks below CS's, if any, and else answers for the present. */
	HRESULT Continue(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags);

	/** @brief The swap chain's own Present, while Running: the last real present's result, with nothing presented. */
	HRESULT Answer();

	/** @brief Whether this thread's real present must go past the hooks below CS's: the render thread, while On. */
	bool PassesHooks();

	/** @brief CS's hook, on a real present's entry: the engine's arguments, for the plugins' calls. a_caller is its return address. */
	void NoteEntry(UINT a_syncInterval, UINT a_flags, const void* a_caller);

	/** @brief CS's hook, after a real present: its result, for the plugins' calls. */
	void NoteResult(HRESULT a_result);

	/** @brief One real present of the swap chain. */
	void NotePresent();

	/** @brief Render owner, around a routed render: counts the renders that presented other than once. */
	void BeginRender();
	void EndRender();

	/** @brief Counts since the start. */
	struct Counts
	{
		std::uint64_t updates = 0;    // routed updates that called the hooks
		std::uint64_t answered = 0;   // Present calls those hooks made that reached the swap chain's own Present
		std::uint64_t offThread = 0;  // hooks entered on the render thread
		std::uint64_t presents = 0;   // real presents, on every thread
		std::uint64_t renders = 0;    // routed renders
		std::uint64_t without = 0;    // of those, the ones that presented nothing (a held load)
		std::uint64_t several = 0;    // and the ones that presented more than once
		std::uint64_t hookUs = 0, hookMaxUs = 0;
	};
	/** @brief Any thread. */
	Counts Totals();

	/** @brief One line for the snapshot log since the last one. Empty without hooks or while not On. */
	std::string TakeStatsLine();
}
