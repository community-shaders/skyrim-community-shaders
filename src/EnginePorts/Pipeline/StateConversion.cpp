#include "EnginePorts/Pipeline/StateConversion.h"

#include "RenderGraph/Fatal.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <format>
#include <initializer_list>

namespace RenderGraph::Engine::Pipeline
{
	namespace
	{
		bool BlendFactorOf(D3D11_BLEND a_blend, rhi::BlendFactor& a_out)
		{
			using F = rhi::BlendFactor;
			// From D3D11_BLEND_ZERO on. D3D11 has no 12 and 13.
			static constexpr F kFactors[]{ F::Zero, F::One, F::SrcColor, F::InvSrcColor, F::SrcAlpha, F::InvSrcAlpha, F::DstAlpha, F::InvDstAlpha,
				F::DstColor, F::InvDstColor, F::SrcAlphaSat, F::Zero, F::Zero, F::BlendFactor, F::InvBlendFactor, F::Src1Color, F::InvSrc1Color,
				F::Src1Alpha, F::InvSrc1Alpha };
			static_assert(std::size(kFactors) == D3D11_BLEND_INV_SRC1_ALPHA);
			if (a_blend < D3D11_BLEND_ZERO || a_blend > D3D11_BLEND_INV_SRC1_ALPHA || (a_blend > D3D11_BLEND_SRC_ALPHA_SAT && a_blend < D3D11_BLEND_BLEND_FACTOR))
				return false;
			a_out = kFactors[a_blend - D3D11_BLEND_ZERO];
			return true;
		}

		bool BlendOpOf(D3D11_BLEND_OP a_op, rhi::BlendOp& a_out)
		{
			// D3D11 starts at 1 and rhi at 0, in the same order.
			if (a_op < D3D11_BLEND_OP_ADD || a_op > D3D11_BLEND_OP_MAX)
				return false;
			a_out = static_cast<rhi::BlendOp>(a_op - D3D11_BLEND_OP_ADD);
			return true;
		}

		bool IsCompare(D3D11_COMPARISON_FUNC a_func) { return a_func >= D3D11_COMPARISON_NEVER && a_func <= D3D11_COMPARISON_ALWAYS; }

		bool IsStencilOp(D3D11_STENCIL_OP a_op) { return a_op >= D3D11_STENCIL_OP_KEEP && a_op <= D3D11_STENCIL_OP_DECR; }

		bool IsAddress(D3D11_TEXTURE_ADDRESS_MODE a_mode) { return a_mode >= D3D11_TEXTURE_ADDRESS_WRAP && a_mode <= D3D11_TEXTURE_ADDRESS_MIRROR_ONCE; }

		bool IsFill(D3D11_FILL_MODE a_mode) { return a_mode == D3D11_FILL_WIREFRAME || a_mode == D3D11_FILL_SOLID; }

		bool IsCull(D3D11_CULL_MODE a_mode) { return a_mode >= D3D11_CULL_NONE && a_mode <= D3D11_CULL_BACK; }

		bool IsFilter(D3D11_FILTER a_filter)
		{
			// D3D11_FILTER bits: mip linear 0x1, mag linear 0x4, min linear 0x10, anisotropic 0x40 (only with all three), reduction in 0x180 (any value).
			constexpr std::uint32_t kLinear = 0x15, kAnisotropic = 0x40, kReduction = 0x180;
			const auto sampling = static_cast<std::uint32_t>(a_filter) & ~kReduction;
			return !(sampling & ~kLinear) || sampling == (kAnisotropic | kLinear);
		}

		bool ValidFace(const D3D11_DEPTH_STENCILOP_DESC& a_face)
		{
			return IsStencilOp(a_face.StencilFailOp) && IsStencilOp(a_face.StencilDepthFailOp) && IsStencilOp(a_face.StencilPassOp) && IsCompare(a_face.StencilFunc);
		}

		[[noreturn]] void NotD3D11(std::string_view a_what, int a_value)
		{
			::RenderGraph::Fatal("D3D11 state conversion", std::format("{} {} is not a D3D11 value", a_what, a_value));
		}

		bool Refuse(std::string& a_error, std::string a_why)
		{
			a_error = std::move(a_why);
			return false;
		}

		// D3D11 starts at 1 and rhi at 0, in the same order.
		rhi::StencilOp StencilOpOf(D3D11_STENCIL_OP a_op)
		{
			if (!IsStencilOp(a_op))
				NotD3D11("stencil op", a_op);
			return static_cast<rhi::StencilOp>(a_op - D3D11_STENCIL_OP_KEEP);
		}

		rhi::StencilFaceState FaceOf(const D3D11_DEPTH_STENCILOP_DESC& a_face)
		{
			return { .failOp = StencilOpOf(a_face.StencilFailOp),
				.depthFailOp = StencilOpOf(a_face.StencilDepthFailOp),
				.passOp = StencilOpOf(a_face.StencilPassOp),
				.func = CompareFromD3D11(a_face.StencilFunc) };
		}

		bool Reads(const D3D11_BLEND_DESC& a_desc, std::initializer_list<D3D11_BLEND> a_factors)
		{
			const UINT targets = a_desc.IndependentBlendEnable ? 8u : 1u;
			for (UINT i = 0; i < targets; ++i) {
				const auto& target = a_desc.RenderTarget[i];
				if (!target.BlendEnable)
					continue;
				for (const auto factor : a_factors) {
					if (target.SrcBlend == factor || target.DestBlend == factor || target.SrcBlendAlpha == factor || target.DestBlendAlpha == factor)
						return true;
				}
			}
			return false;
		}
	}

	bool BlendFromD3D11(const D3D11_BLEND_DESC& a_desc, rhi::BlendState& a_out, std::string& a_error)
	{
		a_out = {};
		a_out.alphaToCoverage = a_desc.AlphaToCoverageEnable != FALSE;
		a_out.independentBlend = a_desc.IndependentBlendEnable != FALSE;
		a_out.numAttachments = 8;
		for (std::uint32_t i = 0; i < 8; ++i) {
			const auto& source = a_desc.RenderTarget[a_out.independentBlend ? i : 0];
			auto& target = a_out.attachments[i];
			target.enable = source.BlendEnable != FALSE;
			target.writeMask = static_cast<rhi::ColorWriteEnable>(source.RenderTargetWriteMask & 0xF);
			if (!BlendFactorOf(source.SrcBlend, target.srcColor) || !BlendFactorOf(source.DestBlend, target.dstColor) ||
				!BlendOpOf(source.BlendOp, target.colorOp) || !BlendFactorOf(source.SrcBlendAlpha, target.srcAlpha) ||
				!BlendFactorOf(source.DestBlendAlpha, target.dstAlpha) || !BlendOpOf(source.BlendOpAlpha, target.alphaOp))
				// D3D11 validates a disabled target's factors too, so a bad value is a real error.
				return Refuse(a_error, std::format("target {} has a blend factor or op that is not a D3D11 value", i));
		}
		return true;
	}

	bool ReadsBlendFactor(const D3D11_BLEND_DESC& a_desc)
	{
		return Reads(a_desc, { D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR });
	}

	bool UsesDualSource(const D3D11_BLEND_DESC& a_desc)
	{
		return Reads(a_desc, { D3D11_BLEND_SRC1_COLOR, D3D11_BLEND_INV_SRC1_COLOR, D3D11_BLEND_SRC1_ALPHA, D3D11_BLEND_INV_SRC1_ALPHA });
	}

	rhi::CompareOp CompareFromD3D11(D3D11_COMPARISON_FUNC a_func)
	{
		if (!IsCompare(a_func))
			NotD3D11("comparison function", a_func);
		return static_cast<rhi::CompareOp>(a_func - D3D11_COMPARISON_NEVER);
	}

	bool ValidDepthStencil(const D3D11_DEPTH_STENCIL_DESC& a_desc, std::string& a_error)
	{
		if (a_desc.DepthEnable && a_desc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO && a_desc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ALL)
			return Refuse(a_error, std::format("depth write mask {}", static_cast<int>(a_desc.DepthWriteMask)));
		if (a_desc.DepthEnable && !IsCompare(a_desc.DepthFunc))
			return Refuse(a_error, std::format("depth function {}", static_cast<int>(a_desc.DepthFunc)));
		if (a_desc.StencilEnable && (!ValidFace(a_desc.FrontFace) || !ValidFace(a_desc.BackFace)))
			return Refuse(a_error, "a stencil face's op or function");
		return true;
	}

	bool ValidRasterizer(const D3D11_RASTERIZER_DESC& a_desc, std::string& a_error)
	{
		if (!IsFill(a_desc.FillMode))
			return Refuse(a_error, std::format("fill mode {}", static_cast<int>(a_desc.FillMode)));
		if (!IsCull(a_desc.CullMode))
			return Refuse(a_error, std::format("cull mode {}", static_cast<int>(a_desc.CullMode)));
		return true;
	}

	bool ValidSampler(const D3D11_SAMPLER_DESC& a_desc, std::string& a_error)
	{
		for (const auto mode : { a_desc.AddressU, a_desc.AddressV, a_desc.AddressW })
			if (!IsAddress(mode))
				return Refuse(a_error, std::format("address mode {}", static_cast<int>(mode)));
		const auto filter = static_cast<std::uint32_t>(a_desc.Filter);
		if (!IsFilter(a_desc.Filter))
			return Refuse(a_error, std::format("filter {:#x}", filter));
		// D3D11_FILTER bits: anisotropic 0x40, comparison reduction 0x80.
		if ((filter & 0x40) && a_desc.MaxAnisotropy > D3D11_REQ_MAXANISOTROPY)
			return Refuse(a_error, std::format("max anisotropy {}", a_desc.MaxAnisotropy));
		if ((filter & 0x180) == 0x80 && !IsCompare(a_desc.ComparisonFunc))
			return Refuse(a_error, std::format("comparison function {}", static_cast<int>(a_desc.ComparisonFunc)));
		return true;
	}

	rhi::DepthStencilState DepthStencilFromD3D11(const D3D11_DEPTH_STENCIL_DESC& a_desc)
	{
		rhi::DepthStencilState out{};
		// A disabled test's fields are D3D11's normalized ones (no depth writes, Always; default masks, Keep and Always faces).
		out.depthEnable = a_desc.DepthEnable != FALSE;
		out.depthWrite = out.depthEnable && a_desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
		out.depthFunc = out.depthEnable ? CompareFromD3D11(a_desc.DepthFunc) : rhi::CompareOp::Always;
		out.stencilEnable = a_desc.StencilEnable != FALSE;
		if (out.stencilEnable) {
			out.stencilReadMask = a_desc.StencilReadMask;
			out.stencilWriteMask = a_desc.StencilWriteMask;
			out.front = FaceOf(a_desc.FrontFace);
			out.back = FaceOf(a_desc.BackFace);
		}
		return out;
	}

	rhi::RasterState RasterFromD3D11(const D3D11_RASTERIZER_DESC& a_desc)
	{
		if (!IsFill(a_desc.FillMode))
			NotD3D11("fill mode", a_desc.FillMode);
		if (!IsCull(a_desc.CullMode))
			NotD3D11("cull mode", a_desc.CullMode);
		rhi::RasterState out{};
		out.fill = a_desc.FillMode == D3D11_FILL_WIREFRAME ? rhi::FillMode::Wireframe : rhi::FillMode::Solid;
		// D3D11 starts at 1 and rhi at 0, in the same order.
		out.cull = static_cast<rhi::CullMode>(a_desc.CullMode - D3D11_CULL_NONE);
		out.frontCCW = a_desc.FrontCounterClockwise != FALSE;
		out.depthBias = static_cast<float>(a_desc.DepthBias);
		out.depthBiasClamp = a_desc.DepthBiasClamp;
		out.slopeScaledDepthBias = a_desc.SlopeScaledDepthBias;
		out.depthClip = a_desc.DepthClipEnable != FALSE;
		return out;
	}

	rhi::SamplerDesc SamplerFromD3D11(const D3D11_SAMPLER_DESC& a_desc)
	{
		const auto address = [](D3D11_TEXTURE_ADDRESS_MODE a_mode) {
			if (!IsAddress(a_mode))
				NotD3D11("sampler address mode", a_mode);
			// D3D11 starts at 1 and rhi at 0, in the same order.
			return static_cast<rhi::AddressMode>(a_mode - D3D11_TEXTURE_ADDRESS_WRAP);
		};
		rhi::SamplerDesc desc{};
		// D3D11_FILTER bits: mip linear 0x1, mag linear 0x4, min linear 0x10, anisotropic 0x40, reduction in 0x180.
		const auto filter = static_cast<std::uint32_t>(a_desc.Filter);
		const bool anisotropic = (filter & 0x40) != 0;
		desc.mipFilter = (filter & 0x1) || anisotropic ? rhi::MipFilter::Linear : rhi::MipFilter::Nearest;
		desc.magFilter = (filter & 0x4) || anisotropic ? rhi::Filter::Linear : rhi::Filter::Nearest;
		desc.minFilter = (filter & 0x10) || anisotropic ? rhi::Filter::Linear : rhi::Filter::Nearest;
		desc.maxAnisotropy = anisotropic ? (std::max)(1u, static_cast<std::uint32_t>(a_desc.MaxAnisotropy)) : 1u;
		switch (filter & 0x180) {
		case 0x80:
			desc.compareEnable = true;
			desc.reduction = rhi::ReductionMode::Comparison;
			desc.compareOp = CompareFromD3D11(a_desc.ComparisonFunc);
			break;
		case 0x100:
			desc.reduction = rhi::ReductionMode::Min;
			break;
		case 0x180:
			desc.reduction = rhi::ReductionMode::Max;
			break;
		default:
			break;
		}
		desc.addressU = address(a_desc.AddressU);
		desc.addressV = address(a_desc.AddressV);
		desc.addressW = address(a_desc.AddressW);
		desc.mipLodBias = a_desc.MipLODBias;
		desc.minLod = a_desc.MinLOD;
		desc.maxLod = a_desc.MaxLOD;
		const auto border = [&](float a_r, float a_g, float a_b, float a_a) {
			return a_desc.BorderColor[0] == a_r && a_desc.BorderColor[1] == a_g && a_desc.BorderColor[2] == a_b && a_desc.BorderColor[3] == a_a;
		};
		if (border(0.0f, 0.0f, 0.0f, 0.0f))
			desc.borderPreset = rhi::BorderPreset::TransparentBlack;
		else if (border(0.0f, 0.0f, 0.0f, 1.0f))
			desc.borderPreset = rhi::BorderPreset::OpaqueBlack;
		else if (border(1.0f, 1.0f, 1.0f, 1.0f))
			desc.borderPreset = rhi::BorderPreset::OpaqueWhite;
		else
			desc.borderPreset = rhi::BorderPreset::Custom;
		std::copy(std::begin(a_desc.BorderColor), std::end(a_desc.BorderColor), desc.borderColor);
		return desc;
	}
}
