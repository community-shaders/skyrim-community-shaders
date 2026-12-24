#pragma once

// The full-resolution scene depth Screen Space Shadows' graph passes trace in. Include <rhi_interop_vulkan.h> before it.

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"

#include <string_view>

namespace ScreenSpaceShadowsDetail
{
	/** @brief The z-prepass copy, or Terrain Blending's published blended depth. */
	struct DepthSource
	{
		FrameAnchors::Texture resource;
		std::string_view published;

		explicit operator bool() const { return resource || !published.empty(); }
		bool operator==(const DepthSource&) const = default;
	};

	/**
	* @brief Terrain Blending's published blended depth while its graph path blends in the revision, else the z-prepass copy,
	* since a D3D11 import is not ordered after its writer. ORGTerrainBlending::BlendsDepthIn switches its blend and this in one revision.
	*/
	DepthSource DepthFor(const RenderGraph::Frame::Inputs& a_in);

	const char* DepthLabel(const DepthSource& a_depth);
}
