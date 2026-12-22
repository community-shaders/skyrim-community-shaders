#pragma once

// What the files of this folder share.

#include "Sections.h"

#include "Diagnostics/Capture/Helpers.h"

#include <string>
#include <utility>

namespace Diagnostics::Sections
{
	/** @brief An adapter's LUID. Both zero: the one the process uses most. */
	struct Luid
	{
		std::uint32_t low = 0;
		std::int32_t high = 0;
	};

	/** @brief The adapter of the game's D3D11 device, which the kernel's figures are read for. Render thread. */
	Luid GameAdapter();

	/** @brief environment.json's device part: the DXGI adapter, the graph device and the native backend. Render thread. */
	nlohmann::json DeviceJson();

	const Scene& TheScene();

	void InstallHost();
	void RegisterEnvironment();
	void RegisterFrameCapture();
	void RegisterFrameContents();
	void RegisterFrames();
	void RegisterLogs();
	void RegisterMemory();
	void RegisterTraces();

	/** @brief Lets go of what a cancelled frame/ still holds of the graphs, once that is safe. Render thread, every Present. */
	void ReleaseFrameCapture();
}
