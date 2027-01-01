#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps the engine's automatic dynamic resolution off: CS upscalers render at a fixed fraction of the display size.
 *
 * Main::DrawFrame (SE 35556 / AE 36555) calls Main::SetDRS (SE 75706 / AE 77515) at +0x2D every frame, its only call. It steps the ratios
 * as Main::DrawFrame's auto-scale step asks, which runs with bEnableAutoDynamicResolution:Display set. That step only leaves a request in the
 * graphics state (SE 75708 / AE 77517), so without the call the ratios stay at the 1 they start with. The DynamicResolution console
 * command still writes the ratios itself.
 */
struct AutoDynamicResolutionFix : EngineFix
{
	std::string GetName() override { return "Auto Dynamic Resolution Off"; }

	Result Install() override;
};
