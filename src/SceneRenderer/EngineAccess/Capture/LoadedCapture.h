#pragma once

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/WriteStamps.h"

#include <cstdint>

namespace SceneRenderer::LoadedCapture
{
	/**
	 * @brief A loader thread finishes a reference's 3D some time before the main thread attaches it, so the capture the attach needs is taken
	 * then and waits in a table by its root. Every write hook marks what it wrote. At the attach, after it took its number:
	 * - the root's own record is read again, since the engine writes it without a hook;
	 * - a write below the root on a node, a geometry, a skin or a mesh, or another list of the root's children, refuses the capture;
	 * - a write on a property, an alpha property or a material has only those records read again.
	 * An attach that finds no entry captures the subtree itself.
	 */

	namespace Detail
	{
		inline WriteStamps<> stamps;
	}

	/** @brief Any thread, in a write hook. After the engine's store and before the write takes its sequence number. */
	inline void NoteWrite(const void* a_key) noexcept
	{
		if (a_key)
			Detail::stamps.Mark(a_key);
	}

	/** @brief Fatal with a SceneWriterFramework that has no loaded event. */
	void Install();

	/** @brief In the attach hook, inside its SequenceHold and after a_out.sequence was taken. False with a_out as it was when the capture does not hold. */
	bool TakeOver(const RE::NiAVObject& a_root, SceneCapture::Records& a_out);

	/** @brief Main thread, once an update. Lets go of entries past their age. */
	void Update();
	/** @brief Any thread. Lets go of every entry, for a new game or another save, whose world never attaches them. */
	void Clear();
}
