#pragma once

// The graphics mode: the API Community Shaders draws with, and whether the engine runs in lockstep. GraphicsAPI::ApplyAtBoot chooses both once.
// Native::Active() asks whether the device exists yet.

namespace RenderGraph::Mode
{
	enum class Kind
	{
		NativeVulkan,
		NativeD3D12,
	};

	/** @brief Once, by GraphicsAPI::ApplyAtBoot. */
	void Resolve(Kind a_kind, bool a_lockstep);

	/** @brief Fatal before Resolve. Any thread. */
	Kind Current();

	/** @brief For logs and diagnostics. */
	const char* Name(Kind a_kind);
	/** @brief As the Graphics API menu names it, translated. */
	const char* Label(Kind a_kind);

	/** @brief The menu's "Multithreaded engine" off: every update renders on the game thread right after its game frame, with no render
	*  thread, simulation lane or presentation interpolation. Any thread. */
	bool Lockstep();

	inline bool NativeD3D12() { return Current() == Kind::NativeD3D12; }
}
