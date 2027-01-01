#pragma once

#include <cstdint>

/**
 * @brief Reports what the engine's context (a native handle) drops: a draw or dispatch of the engine that no port took, and the scene of another plugin.
 *
 * A dropped engine draw is logged once per call stack. In development builds it is an EngineDraw tap error too.
 */
namespace RenderGraph::Engine::DrawCensus
{
	void Install();

	/** @brief A call of the engine's context that reaches nothing: its vtable slot and the caller. Only draws and dispatches count. Any thread. */
	void NoteCall(std::uint16_t a_slot, void* a_caller);

	/** @brief Install time. a_take is asked first in every Renderer::SubmitAccumulator. When it returns true the engine's submit does not run. */
	void SetForeignSubmit(bool (*a_take)(const void* a_caller, void* a_camera, void* a_accumulator));
}
