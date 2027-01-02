// The report at Present: culling always, the rest with CS_DCLF_STATS.

#include "Draws.h"
#include "Engine.h"
#include "Scene.h"
#include "SceneRenderer/Observe/ReportSchedule.h"

#include <algorithm>

#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"

namespace DCLF::Reports
{
	void RenderThread(std::uint32_t a_frame)
	{
		if (!Due(a_frame))
			return;
		std::string features;
		for (const auto& lines : Extensions::RegisteredReportLines())
			if (lines.point == Api::ReportPoint::Frame && (lines.always || FullStatistics()))
				lines.text(features);
		LogLines(features);
		LogLines(CpuPipelineLine());
		const auto& draws = IndirectDraws::Get().GetStats();
		const auto faults = IndirectDraws::Get().TakeCountedFaults();
		const auto counted = [&](std::uint32_t a_word) { return draws.counts[a_word]; };
		const std::uint32_t drawn = counted(Draws::kCountDrawnWord), tested = counted(Draws::kCountTestedWord);
		if (drawn || tested) {
			const std::uint32_t culled = counted(Draws::kCountCulledWord), occluded = counted(Draws::kCountOccludedWord), rejected = culled + occluded;
			logger::info("[DCLF] culling: {} draws written, {} of {} tested were rejected ({:.1f}%: {} outside the frustum, {} occluded)",
				drawn, rejected, tested, tested ? 100.0 * rejected / tested : 0.0, culled, occluded);
			if (const auto retests = counted(Draws::kCountRetestsWord))
				logger::info("[DCLF] two-phase culling: phase 2 ran over the {} inputs phase 1 left to retest, and wrote {} depth draws", retests,
					counted(Draws::kCountDrawnPhaseTwoWord));
			const auto* impl = Diagnostics::DrawsView::Find();
			const auto* scene = impl ? impl->scene.get() : nullptr;
			if (const auto numbered = counted(Draws::kCountFoliageNumbersWord))
				logger::info("[DCLF] foliage IDs: {} draws numbered, {} pose groups of {}, {} objects drawn as before for want of room; {} pixels lit from IDs, {} of draws not lit so",
					numbered, counted(Draws::kCountFoliagePoseGroupsWord), scene && scene->foliage ? Draws::NamedUnits(impl->Adopted(), scene->foliage->posed) : 0,
					counted(Draws::kCountFoliageRasterWord), counted(Draws::kCountFoliagePixelsWord), counted(Draws::kCountFoliageUnlitWord));
		}
		// Every colour run since the last report.
		if (faults.foliageBadIds)
			logger::error("[DCLF] foliage IDs: {} pixels name no draw or vertex, one of them {:08X} {:08X} of {} draws, its draw with {} vertices", faults.foliageBadIds,
				faults.foliageBadId[0], faults.foliageBadId[1], faults.foliageBadId[2], faults.foliageBadId[3]);
		if (faults.unplannedDraws || faults.bucketOverflow)
			logger::warn("[DCLF] plain buckets: {} colour draws without a bucket, {} past their bucket's capacity <- BUCKET DROP", faults.unplannedDraws, faults.bucketOverflow);
		if (faults.deferredDropped)
			logger::warn("[DCLF] deferred ranges: {} draws dropped (no bucket or no room) <- DEFERRED DROP", faults.deferredDropped);
		logger::info("[DCLF] {}", GpuTextures::Get().DescribeFailures());
		if (!FullStatistics())
			return;
		const auto& shaders = ShaderPrograms::Get().GetStats();
		logger::info("[DCLF] SPIR-V programs: {} requested, {} ready ({} stages from cache), {} failed", shaders.requested, shaders.ready, shaders.fromCache, shaders.failed);
		// Queue waits are what hold a disk cache hit for seconds after a load.
		const auto pump = TakeBuildPumpStats();
		const auto kind = [](const BuildPumpStats::Kind& a_kind) {
			return fmt::format("{} tasks, queued p50 {:.0f} ms p95 {:.0f} max {:.0f}, ran p50 {:.1f} ms p95 {:.1f} max {:.0f} ({:.0f} ms in all)", a_kind.tasks, a_kind.wait.p50,
				a_kind.wait.p95, a_kind.wait.max, a_kind.run.p50, a_kind.run.p95, a_kind.run.max, a_kind.run.total);
		};
		if (std::ranges::any_of(pump.kinds, [](const auto& a_kind) { return a_kind.tasks != 0; }))
			logger::info(
				"[DCLF] build pump ({} foreground and {} background at once, at most {} running and {} queued): shader stages {}; pipeline builds {}; "
				"a reload's {}; background builds {}",
				pump.width, pump.backgroundWidth, pump.peakRunning, pump.deepest, kind(pump.kinds[0]), kind(pump.kinds[1]), kind(pump.kinds[2]), kind(pump.kinds[3]));
		const auto& indirect = DrawPipelines::Get().GetStats();
		const auto failed = [](std::uint32_t a_count) { return a_count ? fmt::format("{} failed <- FAILED", a_count) : std::string("0 failed"); };
		std::string familyLanes;
		for (std::size_t d = 0; d < indirect.drawFamilies.size(); ++d)
			if (const auto& family = indirect.drawFamilies[d]; family.ready || family.failed)
				familyLanes += fmt::format("; {}: {} built, {}", Extensions::DrawFamilies()[d].program.label, family.ready, failed(family.failed));
		logger::info(
			"[DCLF] pipelines: main {} built, {} held, {}; the scene waited for {} keys in play ({:.1f} ms longest); shadow {} built, {}; forward {} built, {}{}",
			indirect.main.ready, indirect.resident, failed(indirect.main.failed), indirect.waits, indirect.waitLongestMs, indirect.shadow.ready, failed(indirect.shadow.failed),
			indirect.forward.ready, failed(indirect.forward.failed), familyLanes);
		const auto& textures = GpuTextures::Get().GetStats();
		logger::info("[DCLF] indirect draws (last frame): {} candidates built from {} material rows; {} epochs, {} not ready; textures {} live in {} registry slots, {} cleanup pending",
			draws.drawn, draws.records, draws.epochs, draws.notReady, textures.cached, textures.registrySlots, textures.cleanupPending);
		if (draws.frameTexturesMissing) {
			std::string registers;
			for (std::uint32_t t = 0; t < 128; ++t)
				if ((draws.frameTexturesMissingRegisters[t >> 6] >> (t & 63)) & 1)
					registers += fmt::format(" t{}", t);
			logger::warn("[DCLF] frame textures (last colour epoch): {} reads of registers the commit could not resolve, which read zero:{}", draws.frameTexturesMissing, registers);
		}
		LogLines(IndirectDraws::Get().EpochReport());
		{
			const auto& shadow = IndirectDraws::Get().GetShadowStats();
			std::string notReadyReasons;
			for (std::size_t r = 0; r < shadow.notReadyReasons.size(); ++r)
				if (shadow.notReadyReasons[r])
					notReadyReasons += fmt::format(" {}={}", kShadowNotReadyNames[r], shadow.notReadyReasons[r]);
			logger::info("[DCLF] shadow views: {} captured, {} drawn, {} not ready ({}); last mode {} inputs ({} casters waiting, {} of them for a texture), {} records; the set's casters {} / {} / {} (plain / clamped / paraboloid); {} members a shadow build could not draw{}{}",
				shadow.views, shadow.viewsDrawn, shadow.notReady, notReadyReasons.empty() ? "-" : notReadyReasons.c_str() + 1, shadow.inputs, shadow.deferredPipelines,
				shadow.skippedTexture, shadow.records, shadow.casters[0], shadow.casters[1], shadow.casters[2], shadow.setWaiting, shadow.setWaiting ? " <- SET SHADOW" : "",
				shadow.setWaitingFirst.empty() ? "" : " (first: " + shadow.setWaitingFirst + ")");
			IndirectDraws::Get().ResetShadowStats();
		}
		if (draws.residentInputs || draws.residentResyncs)
			logger::info(
				"[DCLF] persistent draws (last frame, colour): {} kept inputs, {} sequences, {} not drawable; since the start {} region "
				"versions uploaded, {} resyncs (log {}, shrunk {}, fit {}), {} decal count moves",
				draws.residentInputs, draws.residentDraws, draws.residentUndrawable, draws.residentEpochs, draws.residentResyncs,
				draws.residentResyncBy[0], draws.residentResyncBy[1], draws.residentResyncBy[2], draws.residentDecalRetakes);
		logger::info("[DCLF] leases on the game's buffers: {}", GpuResources::Leases());
	}
}
