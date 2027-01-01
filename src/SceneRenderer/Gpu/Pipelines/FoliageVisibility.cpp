// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SceneRenderer/Gpu/Pipelines/FoliageVisibility.h"

#include "EnginePorts/Targets/EngineTargets.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/DeclaredTargets.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "ShaderCache.h"
#include "Utils/Switches.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <rhi_helpers.h>

namespace SceneRenderer::FoliageVisibility
{
	namespace
	{
		std::atomic<bool> supported{ false };

		std::string Missing(std::span<const DXGI_FORMAT> a_formats)
		{
			const auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return "a render graph device";
			const auto device = org::host::Device(*host);
			::ShaderFeatureInfo shader{};
			if (!rhi::IsOk(device.QueryFeatureInfo(&shader.header)))
				return "the device's shader features";
			if (!shader.barycentrics)
				return "shader barycentrics";
			// The auto pipeline draws exteriors CPU-driven on the legacy binding models (GraphConditions.cpp), and only the GPU pipeline has the path.
			if (::RenderGraph::Backend::IsD3D12() ? !shader.unifiedResourceHeaps :
													(!shader.unboundedDescriptorTables || rhi::vulkan::GetBindingModel(device) == rhi::vulkan::BindingModel_DescriptorSets))
				return "the current binding model";
			::IndirectCommandsFeatureInfo indirect{};
			if (!rhi::IsOk(device.QueryFeatureInfo(&indirect.header)) || !indirect.countedDraws)
				return "counted indirect draws";
			for (std::size_t i = 0; i < a_formats.size(); ++i) {
				rhi::FormatSupport support{};
				if (a_formats[i] == DXGI_FORMAT_UNKNOWN || !rhi::IsOk(device.QueryFormatSupport(rhi::helpers::ToRHI(a_formats[i]), support)) ||
					!(support.usage & rhi::FU_UnorderedAccess) || !(support.usage & rhi::FU_RenderTarget))
					return fmt::format("typed stores to main target {}'s format ({})", i, static_cast<std::uint32_t>(a_formats[i]));
			}
			return {};
		}

		bool Decide(std::span<const DXGI_FORMAT> a_formats)
		{
			const auto missing = Missing(a_formats);
			if (missing.empty())
				logger::info("[DCLF] foliage visibility: on; trees are drawn as IDs and lit in compute where the GPU pipeline draws the main view");
			else
				logger::info("[DCLF] foliage visibility: off, the device lacks {}; trees are drawn and lit as every other object", missing);
			supported.store(missing.empty(), std::memory_order_release);
			return missing.empty();
		}
	}

	void Plan()
	{
		if (::Switches::Off("CS_DCLF_FOLIAGE_VISBUF")) {
			logger::info("[DCLF] foliage visibility: off (CS_DCLF_FOLIAGE_VISBUF=0)");
			return;
		}
		::RenderGraph::Engine::Targets::PlanStorage(DeclaredTargets::MainPassTargets(), &Decide);
	}

	bool Supported() { return supported.load(std::memory_order_acquire); }

	bool ProgramHasStages(std::uint32_t a_pixelDescriptor, std::uint32_t a_runtimeVertex)
	{
		using Flags = SIE::ShaderCache::LightingShaderFlags;
		constexpr auto kDoAlphaTest = static_cast<std::uint32_t>(Flags::DoAlphaTest), kProjectedUV = static_cast<std::uint32_t>(Flags::ProjectedUV),
					   kTruePbr = static_cast<std::uint32_t>(Flags::TruePbr), kDeferred = static_cast<std::uint32_t>(Flags::Deferred), kTechniqueShift = 24u, kTechniqueMask = 0x3Fu, kTreeAnim = 12u;
		// Only a deferred program writes all the G-buffer's targets. The posed vertices' values lack a projected texture's coordinates and a PBR
		// material's tangent terms.
		return Supported() && ((a_runtimeVertex >> kTechniqueShift) & kTechniqueMask) == kTreeAnim && (a_pixelDescriptor & kDoAlphaTest) && (a_pixelDescriptor & kDeferred) &&
		       !(a_pixelDescriptor & (kProjectedUV | kTruePbr)) && ShaderPrograms::LightingDepthAlpha(a_pixelDescriptor);
	}

	bool KeyDrawsIds(const PipelineKey& a_key)
	{
		const std::uint32_t flags = a_key.rasterFlags;
		return KeyFamily(flags) == Api::ProgramFamily::Count && !RasterDecalGroup(flags) && !RasterTerrainGroup(flags) && !RasterForward(flags) &&
		       !(flags & kRasterAlphaToCoverage) && !RasterLines(flags) && !RasterWireframe(flags) &&
		       ProgramHasStages(a_key.pixelDescriptor, a_key.runtimeVertex);
	}
}
