#pragma once

// Captures of the references' 3D taken on their loader threads, for the attaches to use.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/WriteStamps.h"

#include <atomic>
#include <cstdint>
#include <variant>

namespace DCLF::LoadedCapture
{
	/**
	 * @brief A loader thread finishes a reference's 3D some time before the main thread attaches it. The capture an attach needs is taken
	 * then, and waits in a table by its root. Every write hook marks what it wrote. At the attach, after it took its number:
	 * - the root's own record is read again, since the engine writes it without a hook;
	 * - a write below the root on a node, a geometry or a skin, or another list of the root's children, refuses the capture;
	 * - a write on a property, an alpha property or a material costs only those records, which are read again.
	 * Nothing depends on the table: an attach that finds no entry captures the subtree itself.
	 */

	namespace Detail
	{
		inline WriteStamps<> stamps;
		inline std::atomic<bool> on{ false };
	}

	/**
	 * @brief Any thread, in a write hook: a_key was written. After the engine's store and before the write takes its sequence number. Also
	 * while the captures are off: one that starts after they are turned on must not miss a write that began before.
	 */
	inline void NoteWrite(const void* a_key) noexcept
	{
		if (a_key)
			Detail::stamps.Mark(a_key);
	}
	/** @brief NoteWrite for the object of a_update. */
	inline void NoteUpdate(const SceneCapture::Update& a_update) noexcept
	{
		std::visit(
			[](const auto& a_record) {
				if constexpr (requires { a_record.skin; })
					NoteWrite(a_record.key ? a_record.key : a_record.skin);
				else
					NoteWrite(a_record.key);
			},
			a_update.record);
	}

	/** @brief Subscribes to the loaded event. Off, logged, with a SceneWriterFramework that has none. */
	void Install();
	inline bool On() { return Detail::on.load(std::memory_order_relaxed); }
	/** @brief Any thread. While off, loads are not captured and attaches take no entry. Waiting entries leave by age. */
	void Enable(bool a_on);

	/**
	 * @brief In the attach hook, inside its SequenceHold and after a_out.sequence was taken. The subtree's records, references and material
	 * captures from the load, when they hold. False with a_out as it was otherwise.
	 */
	bool TakeOver(const RE::NiAVObject& a_root, SceneCapture::Records& a_out);

	/** @brief Main thread, once an update. Lets go of entries past their age. */
	void Update();
	/** @brief Any thread. Lets go of every entry. For a new game or another save, whose world never attaches them. */
	void Clear();
}
