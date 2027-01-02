#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
* @brief The contact shadows of Light Limit Fix's lights, at the Prepass anchor: a trace at a quarter of the render size, then the blur.
* Nothing carries over from frame to frame. The published result has half the render size, and is one unshadowed texel while the
* setting or Light Limit Fix is off. A failure is fatal. Render thread throughout.
*/
class LocalContactShadows : public RenderGraph::Port<LocalContactShadows>
{
public:
	static constexpr std::string_view kName = "Local contact shadows";

	static constexpr std::string_view kTextureId = "ScreenSpaceShadows::LocalContact";

	/** @brief At Screen Space Shadows' SetupResources, once a session. */
	void Setup();

	~LocalContactShadows();

private:
	friend class RenderGraph::Port<LocalContactShadows>;
	LocalContactShadows();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
