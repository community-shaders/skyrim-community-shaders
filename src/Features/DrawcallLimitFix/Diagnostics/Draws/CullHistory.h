#pragma once

// A short ring of the main camera's cull counts per frame, so a capture reaches back before its key was pressed. It says which
// stage dropped objects in a bad frame: the frustum or portal stamps, the member results, the fade test or the HZB.

#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace DCLF::Diagnostics::CullHistory
{
	/** @brief One colour execution's count words and the latch values they were counted with. */
	struct CounterRow
	{
		std::uint32_t renderFrame = 0;
		std::uint32_t sceneStep = 0;
		std::uint32_t stamp = 0;   // the latch's visibility stamp
		std::uint32_t inputs = 0;  // the latch's draw count
		bool read = false;         // false when the readback no longer held this execution's words
		bool rebuilt = false;      // the first row after a graph build replaced the readback; executions before it are missing
		std::array<std::uint32_t, Draws::kCountWords> words{};
	};

	/** @brief Render thread, once per colour execution whose words were read back. */
	void NoteCounters(const CounterRow& a_row);
	/**
	 * @brief The capture's files, from the rows held now. Rows from scene step a_startStep to a_endStep are marked as in the window.
	 * Any thread.
	 */
	std::vector<std::pair<std::string, std::string>> Files(std::uint32_t a_startStep, std::uint32_t a_endStep);
}
