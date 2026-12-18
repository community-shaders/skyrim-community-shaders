#include "FrameSummary.h"

#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "RenderGraph/RenderGraphRuntime.h"

std::vector<std::string> DCLF::Reports::FrameSummary()
{
	std::vector<std::string> lines;
	const auto active = SceneRenderer::ActiveToggles();
	const auto& stats = SceneRenderer::Scene::Coordinator::Get().GetStats();
	const auto pipelineOf = [&](bool a_interior) { return SceneRenderer::Draws::CpuPipelineForCell(active, a_interior) ? (active.cpuRecord == 0 ? "cpu serial" : "cpu indirect") : "gpu"; };
	std::string flags = fmt::format("Active: cull {}, pipeline {} (interiors {}, exteriors {})", active.cullMode,
		SceneRenderer::PipelineName(active.pipeline), pipelineOf(true), pipelineOf(false));
	for (const auto& toggle : SceneRenderer::ToggleTable())
		flags += fmt::format(", {} {}", toggle.name, SceneRenderer::ToggleValue(active, toggle) ? 1 : 0);
	lines.push_back(std::move(flags));
	lines.push_back(fmt::format("Tracked geometry: {} (under {} category nodes)", stats.tracked, stats.categoryNodes));
	lines.push_back(fmt::format("Objects this frame: {}, geometries: {}, pipelines: {}", stats.objects, stats.geometries, stats.pipelines));
	for (std::size_t i = 1; i < stats.ineligible.size(); ++i)
		if (stats.ineligible[i])
			lines.push_back(fmt::format("Not drawn ({}): {}", SceneRenderer::kIneligibleNames[i], stats.ineligible[i]));
	const auto& draws = SceneRenderer::IndirectDraws::Get().GetStats();
	lines.push_back(fmt::format("Indirect draws: {} drawn from {} records, {} epochs; culling tested {}, rejected {}",
		draws.drawn, draws.records, draws.epochs, draws.cullTested, draws.cullRejected));
	if (const auto& gpu = RenderGraphRuntime::Get().GpuTimingSummary(); !gpu.empty())
		lines.push_back("GPU (ORG pass timestamps, last report):\n" + gpu);
	const auto set = SceneRenderer::Scene::FrameView::Get().FrameClaims();
	lines.push_back(fmt::format("DCLF set: {} members", set ? static_cast<std::uint32_t>(set->phases.size()) : 0u));
	{
		const auto& shadow = SceneRenderer::IndirectDraws::Get().GetShadowStats();
		lines.push_back(fmt::format("Shadow views (since the last report): {} offered, {} drawn, {} not ready; last view {} inputs, {} records; sampled culling: {} tested, {} rejected",
			shadow.views, shadow.viewsDrawn, shadow.notReady, shadow.inputs, shadow.records, shadow.cullTested, shadow.cullRejected));
		lines.push_back(fmt::format("Shadow views: the set's casters {} / {} / {} (plain / clamped / paraboloid)", shadow.casters[0], shadow.casters[1], shadow.casters[2]));
	}
	return lines;
}
