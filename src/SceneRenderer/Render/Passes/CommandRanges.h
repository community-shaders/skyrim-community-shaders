#pragma once

// The GPU counter ranges graph-recorded draws push into their command buffers, for a counters capture or a timestamp trace
// (RemoteControl's GpuCounters). The shell sets them at static initialisation; while unset, no range is pushed.

namespace SceneRenderer::Draws::CommandRanges
{
	struct Hooks
	{
		/** @brief Whether graph-recorded work pushes its own ranges now. Cheap. */
		bool (*active)() noexcept = nullptr;
		/** @brief Pushes a named range. Returns whether it was pushed: pass that to pop in the same command buffer. */
		bool (*push)(void* a_nativeCommandBuffer, const char* a_name) = nullptr;
		void (*pop)(void* a_nativeCommandBuffer, bool a_pushed) = nullptr;
	};
	inline Hooks hooks;

	inline bool Active() { return hooks.active && hooks.active(); }
}
