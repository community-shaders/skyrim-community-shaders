#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <filesystem>
#include <functional>

// The diagnostic capture's telemetry: one BasicTelemetry session over its frames.
namespace DCLF::Diagnostics
{
	/** @brief Starts the session, whose files go to a_directory. Present's thread. */
	void StartTelemetry(const std::filesystem::path& a_directory);
	/**
	 * @brief Ends the session without writing its files: the function returned does that, on any thread. It gives false when they could
	 * not be written, which is logged. Present's thread.
	 */
	std::function<bool()> EndTelemetry();
}
