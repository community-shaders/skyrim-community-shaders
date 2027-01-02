#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
* @brief Effects11's volumetric rays and sun rays on the render graph, at the PostComposite anchor.
*
* A run gate holds each effect's draws, so an effect that is off this frame does no work and the recordings are kept. The commit asks
* Effects11 what the frame draws. A failed setup is fatal. Render thread throughout.
*/
class SunRaysPasses : public RenderGraph::Port<SunRaysPasses>
{
public:
	static constexpr std::string_view kName = "Effects11 rays";

	/** @brief At Effects11's SetupResources. */
	void Setup();

	/** @brief Once a frame. An effect that was switched gets or loses its textures and passes with the next revision. */
	void ObserveSwitches();

	~SunRaysPasses();

	struct Impl;

private:
	friend class RenderGraph::Port<SunRaysPasses>;
	SunRaysPasses();

	std::unique_ptr<Impl> impl;
};
