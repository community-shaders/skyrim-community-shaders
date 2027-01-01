#pragma once

#include "RenderGraph/Port.h"

#include <d3d11.h>
#include <memory>

/**
* @brief Subsurface Scattering on the render graph at DeferredPasses.
*
* Both modes take the albedo out of the main target's skin and blur the result back into it: Separable in two passes, Burley in one.
* The gate is open only on frames with skin. Any failure is fatal. Render thread throughout.
*/
class SubsurfaceScatteringPasses : public RenderGraph::Port<SubsurfaceScatteringPasses>
{
public:
	static constexpr std::string_view kName = "Subsurface Scattering";

	/** @brief At SetupResources, once a session. */
	void Setup(const D3D11_TEXTURE2D_DESC& a_desc);

	~SubsurfaceScatteringPasses();

private:
	friend class RenderGraph::Port<SubsurfaceScatteringPasses>;
	SubsurfaceScatteringPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
