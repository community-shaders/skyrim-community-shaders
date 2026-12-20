#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps the engine's automatic dynamic resolution off in every mode.
 *
 * Main::DrawFrame (SE 35556 / AE 36555) calls two pieces of it every frame. At +0x2D, Main::SetDRS (SE 75706) moves the current
 * ratios into the previous ones and steps them toward the frame-time target. Near its end, when bEnableAutoDynamicResolution:Display
 * is set, it computes a new scale (SE 75579 / AE 77385) and applies it (SE 75708 / AE 77517). Both calls are removed. The INI bool's
 * only other writer is the DynamicResolution console command, which then changes nothing.
 *
 * CS has no dynamic resolution of its own: an upscaler's render size is a fixed fraction of the display size.
 */
struct AutoDynamicResolutionFix : EngineFix
{
	std::string GetName() override { return "Auto Dynamic Resolution Off"; }

	/** @brief Removes both calls from Main::DrawFrame. */
	void Install() override;
};

/**
 * @brief Clears bEnableAutoDynamicResolution:Display once the INIs are read, and reports the engine's dynamic resolution state.
 *
 * Native mode never writes the engine's ratios or lock, so they keep the values the engine started with. They are expected to
 * be 1: if they are not, they are set to 1 here, so engine code native still runs (FaceGen texture updates, engine viewports)
 * draws at full size.
 */
struct AutoDynamicResolutionIniFix : EngineFix
{
	std::string GetName() override { return "Auto Dynamic Resolution INI"; }

	/** @brief Clears the INI bool and logs the engine's ratios and lock. */
	void Install() override;

	/** @brief Logs the engine's ratios and lock, with a_when saying where in the frame or load this is. */
	static void LogEngineState(std::string_view a_when);
};
