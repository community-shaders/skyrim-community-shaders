#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
* @brief Screen Space Shadows at the Prepass anchor: a clear to white, then the raymarch. Bend's dispatch list changes every frame
* but the recording is kept, so the pass records the list's full capacity and gates the unused entries. The colour passes read the
* output at t45. A failure is fatal. Render thread throughout.
*/
class ScreenSpaceShadowsPasses : public RenderGraph::Port<ScreenSpaceShadowsPasses>
{
public:
	static constexpr std::string_view kName = "Screen Space Shadows";

	static constexpr std::string_view kShadowTextureId = "ScreenSpaceShadows::ShadowTexture";

	/** @brief Once, at SetupResources. The output's size follows the render size. */
	void Setup();

	~ScreenSpaceShadowsPasses();

private:
	friend class RenderGraph::Port<ScreenSpaceShadowsPasses>;
	ScreenSpaceShadowsPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
