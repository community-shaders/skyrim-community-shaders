#include "EnginePorts/Pipeline/Descriptions.h"
#include "RenderGraph/Native/Native.h"

#include "EnginePorts/Pipeline/StateConversion.h"
#include "Globals.h"
#include "Utils/Logging.h"

#include <string_view>

namespace RenderGraph::Engine::Pipeline
{

	namespace
	{
		constexpr std::uint32_t kDepthModes = 6;
		constexpr std::uint32_t kStencilModes = 40;

		template <class D, class Object, class Make>
		std::shared_ptr<const D> Describe(Object* a_object, Make&& a_make)
		{
			if (!a_object)
				return nullptr;
			auto description = std::make_shared<D>();
			a_object->GetDesc(&description->d3d);
			a_make(*description);
			return description;
		}

		template <class T>
		T* TableEntry(REL::RelocationID a_id, std::size_t a_index)
		{
			const REL::Relocation<T**> table{ a_id };
			return table.get()[a_index];
		}
	}

	std::shared_ptr<const BlendDescription> FindBlend(ID3D11BlendState* a_object)
	{
		return Describe<BlendDescription>(a_object, [](BlendDescription& a_description) {
			BlendFromD3D11(a_description.d3d, a_description.rhi, a_description.error);
			a_description.dualSource = UsesDualSource(a_description.d3d);
		});
	}

	std::shared_ptr<const DepthStencilDescription> FindDepthStencil(ID3D11DepthStencilState* a_object)
	{
		return Describe<DepthStencilDescription>(a_object, [](DepthStencilDescription& a_description) {
			a_description.rhi = DepthStencilFromD3D11(a_description.d3d);
		});
	}

	std::shared_ptr<const RasterDescription> FindRaster(ID3D11RasterizerState* a_object)
	{
		return Describe<RasterDescription>(a_object, [](RasterDescription& a_description) {
			a_description.rhi = RasterFromD3D11(a_description.d3d);
		});
	}

	ID3D11DepthStencilState* EngineDepthStencilState(std::uint32_t a_depthMode, std::uint32_t a_stencilMode)
	{
		if (a_depthMode >= kDepthModes || a_stencilMode >= kStencilModes)
			return nullptr;
		return TableEntry<ID3D11DepthStencilState>(RELOCATION_ID(524747, 411362), a_depthMode * kStencilModes + a_stencilMode);
	}

	ID3D11RasterizerState* EngineRasterState(std::uint32_t a_fill, std::uint32_t a_cull, std::uint32_t a_depthBias, std::uint32_t a_scissor)
	{
		if (a_fill >= 2 || a_cull >= 3 || a_depthBias >= 12 || a_scissor >= 2)
			return nullptr;
		return TableEntry<ID3D11RasterizerState>(RELOCATION_ID(524748, 411363), ((a_fill * 3 + a_cull) * 12 + a_depthBias) * 2 + a_scissor);
	}

	ID3D11BlendState* EngineBlendState(std::uint32_t a_mode, std::uint32_t a_alphaToCoverage, std::uint32_t a_writeMode, std::uint32_t a_extra)
	{
		if (a_mode >= 7 || a_alphaToCoverage >= 2 || a_writeMode >= 13 || a_extra >= 2)
			return nullptr;
		return TableEntry<ID3D11BlendState>(RELOCATION_ID(524749, 411364), ((a_mode * 2 + a_alphaToCoverage) * 13 + a_writeMode) * 2 + a_extra);
	}

	ID3D11SamplerState* EngineSamplerState(std::uint32_t a_addressMode, std::uint32_t a_filterMode)
	{
		if (a_addressMode >= 6 || a_filterMode >= 5)
			return nullptr;
		return TableEntry<ID3D11SamplerState>(RELOCATION_ID(524751, 411366), a_addressMode * 5 + a_filterMode);
	}
}
