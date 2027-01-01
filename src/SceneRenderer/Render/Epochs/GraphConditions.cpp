#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Variables.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Observe/ReportEvents.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <algorithm>
#include <atomic>
#include <rhi_interop_vulkan.h>
#include <string>
#include <utility>

namespace SceneRenderer::Draws
{
	namespace
	{
		// The adoption point's thread. The defaults until the first UpdateGraphConditions.
		GraphConditions requested;
		std::atomic<GraphConditions> attachedConditions{ GraphConditions{} };
		static_assert(std::atomic<GraphConditions>::is_always_lock_free);
		// The adoption point's thread.
		bool firstMade = false;
		// DCLF's first build point ran, so the next adoption point makes the first conditions.
		bool firstWanted = false;
	}

	GpuPipelineSupport GpuPipelineSupported()
	{
		static std::atomic<GpuPipelineSupport> known{ GpuPipelineSupport::Unknown };
		if (const auto support = known.load(std::memory_order_acquire); support != GpuPipelineSupport::Unknown)
			return support;
		const auto& pipelines = DrawPipelines::Get();
		const auto* host = RenderGraphRuntime::Get().Host();
		::ShaderFeatureInfo features{};
		if (!pipelines.Enabled() || !host || !rhi::IsOk(host->Device().QueryFeatureInfo(&features.header)))
			return GpuPipelineSupport::Unknown;
		// Pascal reports unbounded tables, but without mutable descriptors BasicRHI runs it on the descriptor-sets model.
		const bool legacy = ::RenderGraph::Backend::IsD3D12() ?
		                        !features.unifiedResourceHeaps :
		                        (!features.unboundedDescriptorTables ||
									rhi::vulkan::GetBindingModel(host->Device()) == rhi::vulkan::BindingModel_DescriptorSets);
		const auto support = !pipelines.GpuDriven() ? GpuPipelineSupport::None : legacy ? GpuPipelineSupport::Poor :
		                                                                                  GpuPipelineSupport::Full;
		auto expected = GpuPipelineSupport::Unknown;
		if (known.compare_exchange_strong(expected, support, std::memory_order_acq_rel) && support != GpuPipelineSupport::Full)
			logger::info("[DCLF] {}", support == GpuPipelineSupport::None ?
										  "the GPU has no counted indirect draws: every cell draws CPU-driven" :
										  "the GPU has the legacy binding model: the auto pipeline draws exteriors CPU-driven too (CS_DCLF_PIPELINE=gpu for the GPU pipeline)");
		return support;
	}

	bool CpuPipelineForCell(Pipeline a_pipeline, bool a_interior)
	{
		const auto support = GpuPipelineSupported();
		if (support == GpuPipelineSupport::None || a_pipeline != Pipeline::Auto)
			return support == GpuPipelineSupport::None || a_pipeline == Pipeline::Cpu;
		return a_interior || support == GpuPipelineSupport::Poor;
	}

	void FirstGraphConditions()
	{
		if (firstMade)
			return;
		firstWanted = true;
		// Builds are asked for only at the adoption point, so otherwise the next Begin makes the first conditions.
		if (RenderGraph::Frame::Boundary::InAdoptionPoint())
			UpdateGraphConditions();
	}

	void UpdateGraphConditions()
	{
		// Before DCLF's first build point nothing of DCLF runs (a main menu Begin).
		if (!firstMade) {
			if (!firstWanted)
				return;
			firstMade = true;
		}
		GraphConditions next;
		next.interior = RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::Interior());
		// Frames keep the old graphs until a Begin adopts a scene recorded on the new ones, with these conditions.
		next.cpuPipeline = CpuPipelineForCell(PipelineSetting().Adopted(), next.interior);
		next.objectPicture = !next.cpuPipeline && DCLF::Diagnostics::objectPicture.wanted && DCLF::Diagnostics::objectPicture.wanted();
		if (next == requested)
			return;
		logger::info("[DCLF] graph conditions: {} cell, {}, {} pipeline{}; the graph is rebuilt", next.interior ? "interior" : "exterior",
			ConfiguredCull() == CullMode::Occlusion ? "two-pass occlusion" : "no occlusion pass (portal and frustum culling)", next.cpuPipeline ? "CPU" : "GPU", next.objectPicture ? ", with a capture's object picture" : "");
		requested = next;
		// Only DCLF's epochs. A hosted segment has no graph of its own.
		RenderGraph::Builds::Wanted rebuild;
		for (std::uint32_t segment = 0; segment < static_cast<std::uint32_t>(RenderGraphRuntime::Segment::Count); ++segment)
			if (SceneRenderer::IsDclfSegment(static_cast<RenderGraphRuntime::Segment>(segment)))
				rebuild.epochs.push_back(RenderGraphRuntime::EpochOf(static_cast<RenderGraphRuntime::Segment>(segment)));
		RenderGraph::Builds::Ask(std::move(rebuild), "Drawcall Limit Fix's graph conditions changed");
	}

	GraphConditions RequestedGraphConditions()
	{
		return requested;
	}

	void AttachGraphConditions(GraphConditions a_conditions)
	{
		attachedConditions.store(a_conditions, std::memory_order_release);
	}

	GraphConditions AttachedGraphConditions()
	{
		return attachedConditions.load(std::memory_order_acquire);
	}

	bool OcclusionTested(const GraphConditions& a_conditions, const Resources& a_resources, const PassFrame& a_frame)
	{
		return a_resources.hzb && ConfiguredCull() == CullMode::Occlusion && !a_conditions.cpuPipeline && a_frame.width && a_frame.height;
	}
}
