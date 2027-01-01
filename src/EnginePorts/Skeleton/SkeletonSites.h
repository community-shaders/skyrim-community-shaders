#pragma once

#include <d3d11.h>

namespace RenderGraph::Engine::Skeleton
{
	/** @brief Setup turns the skeleton on only after the call sites are patched. */
	void MarkInstalled();
}

// The patched call sites. False when the clear is not of an engine target, or has values the passes do not write: the site calls the context.
namespace RenderGraph::Engine::Skeleton::Sites
{
	bool TakeColourClear(ID3D11RenderTargetView* a_view, const FLOAT a_colour[4]);

	bool TakeDepthClear(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil);
}
