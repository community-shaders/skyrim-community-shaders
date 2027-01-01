#pragma once

#include "RenderGraph/FrameAnchors.h"

#include <d3d11.h>

namespace RenderGraph::Frame
{
	class Inputs;
}

/**
* @brief Where Scaleform, Bink, the ImGui overlay and the menus' models draw: uiTarget. The HDR composite writes the whole back buffer as ui.rgb +
* scene * (1 - ui.a), so a draw into the back buffer itself is lost while HDR is on, and what draws into hdrUi also writes in the alpha how much of
* the scene it hides. A draw that changes the scene, such as the screen blood, goes into sceneTarget. HDR Display leaves kFRAMEBUFFER's fields
* alone.
* The slots are stable for the session, so the only variable here is HdrEnabled. Free of ORG and Vulkan includes.
*/
namespace RenderGraph::Engine::UiTargets
{
	struct Targets
	{
		FrameAnchors::Texture backBuffer;   // kFRAMEBUFFER's slot, which the present copies into the swap chain
		FrameAnchors::Texture hdrUi;        // empty without HDR Display
		FrameAnchors::Texture uiTarget;     // hdrUi while HDR is on, else backBuffer
		FrameAnchors::Texture sceneTarget;  // HDR Display's scene texture while HDR is on, else backBuffer
		DXGI_FORMAT backBufferFormat = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT uiFormat = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT sceneFormat = DXGI_FORMAT_UNKNOWN;
		bool hdr = false;  // uiTarget is hdrUi
		bool operator==(const Targets&) const = default;
	};

	/** @brief For a key or a description. The declaration must depend on Vars::HdrEnabled(). */
	Targets Current(const Frame::Inputs& a_in);

	/** @brief For a setup that serves both. Without HDR Display both are the back buffer. */
	Targets With(bool a_hdr);

	/** @brief From the adopted revision. Render thread. */
	Targets Current();

	/** @brief As Current().hdr, but cheap: for draw-time choices. Render thread. */
	bool DrawsIntoHdrUi();
}
