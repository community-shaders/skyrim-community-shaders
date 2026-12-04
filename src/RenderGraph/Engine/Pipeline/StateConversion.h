#pragma once

#include <rhi.h>

#include <d3d11.h>

#include <span>
#include <string>

/** @brief Pure conversions from D3D11 pipeline state descriptions to BasicRHI. Values with no rhi equivalent are reported, not dropped. */
namespace RenderGraph::Engine::Pipeline
{
	/**
	* @brief Without independent blending every attachment copies target 0.
	* @return False when a factor or op is not a D3D11 value. a_error then says which.
	*/
	bool BlendFromD3D11(const D3D11_BLEND_DESC& a_desc, rhi::BlendState& a_out, std::string& a_error);

	bool ReadsBlendFactor(const D3D11_BLEND_DESC& a_desc);

	bool UsesDualSource(const D3D11_BLEND_DESC& a_desc);

	/**
	* @brief The stencil reference is command list state and is not included. a_desc must pass ValidDepthStencil: an enum that is not
	* a D3D11 value is fatal.
	*/
	rhi::DepthStencilState DepthStencilFromD3D11(const D3D11_DEPTH_STENCIL_DESC& a_desc);

	/**
	* @brief ScissorEnable has no rhi field, so a pass uses a scissor covering the target. MultisampleEnable and AntialiasedLineEnable
	* are dropped. a_desc must pass ValidRasterizer: an enum that is not a D3D11 value is fatal.
	*/
	rhi::RasterState RasterFromD3D11(const D3D11_RASTERIZER_DESC& a_desc);

	/**
	* @name What D3D11's state creation refuses: an enum the state uses that is not a D3D11 value. Parts the state ignores (depth with
	* depth off, stencil with stencil off) are not checked. False with a_error naming the field.
	*/
	/** @{ */
	bool ValidDepthStencil(const D3D11_DEPTH_STENCIL_DESC& a_desc, std::string& a_error);
	bool ValidRasterizer(const D3D11_RASTERIZER_DESC& a_desc, std::string& a_error);
	bool ValidSampler(const D3D11_SAMPLER_DESC& a_desc, std::string& a_error);
	/** @} */

	/** @brief A D3D11 comparison function as rhi's, which starts at 0 in the same order. Fatal for a value that is not D3D11's. */
	rhi::CompareOp CompareFromD3D11(D3D11_COMPARISON_FUNC a_func);
}

