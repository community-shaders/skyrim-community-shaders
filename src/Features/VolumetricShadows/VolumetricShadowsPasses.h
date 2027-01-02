#pragma once

#include "RenderGraph/Port.h"

#include <d3d11.h>
#include <memory>
#include <string_view>

/**
* @brief Volumetric Shadows' shadow map downsample and blur, at EarlyPrepass, where the engine's shadow maps are final. Draws read the
* result at t18. A failure is fatal. Render thread throughout.
*/
class VolumetricShadowsPasses : public RenderGraph::Port<VolumetricShadowsPasses>
{
public:
	static constexpr std::string_view kName = "Volumetric Shadows";

	static constexpr std::string_view kShadowCopyId = "VolumetricShadows::ShadowCopy";

	void Setup();

	~VolumetricShadowsPasses();

private:
	friend class RenderGraph::Port<VolumetricShadowsPasses>;
	VolumetricShadowsPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
