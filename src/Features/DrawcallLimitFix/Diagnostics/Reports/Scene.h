#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <cstdint>
#include <sstream>
#include <string>

namespace SceneRenderer
{
	namespace Scene
	{
		class Coordinator;
	}
}

namespace DCLF::Reports
{
	/** @brief When a_sceneFrame crossed into a new window. Coordinator, at a pass's end. */
	void ScenePassEnd(Scene::Coordinator& a_store, std::uint32_t a_sceneFrame);
	/** @brief Render thread, Present, while DCLF runs. */
	void RenderThread(std::uint32_t a_frame);

	/** @brief One log entry for each line of a_text, so none for an empty one. */
	inline void LogLines(const std::string& a_text)
	{
		std::istringstream lines(a_text);
		for (std::string line; std::getline(lines, line);)
			logger::info("{}", line);
	}
}
