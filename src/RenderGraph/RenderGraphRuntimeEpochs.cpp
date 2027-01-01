// RenderGraphRuntime's epoch execution, epoch hooks and failures, and the build points.

#include <OpenRenderGraph/Host/EpochBuilds.h>
#include <OpenRenderGraph/Host/HostStatistics.h>
#include <Render/Runtime/IStatisticsService.h>

#include "RenderGraphRuntimeInternal.h"

#include "Diagnostics/History/History.h"

const char* RenderGraphRuntime::Impl::SegmentLabel(Segment a_segment)
{
	if (const char* label = RenderGraph::Frame::Revision::FragmentSegmentLabel(static_cast<std::uint32_t>(a_segment), false))
		return label;
	if (const auto* anchor = FrameAnchors::NamesOf(static_cast<std::uint32_t>(a_segment)))
		return anchor->label;
	return "CS render graph";
}

const char* RenderGraphRuntime::FeatureOf(std::string_view a_name)
{
	static constexpr std::pair<std::string_view, const char*> kClients[] = {
		{ "cs.pp", "PostProcessing" },
		{ "cs.upscaling", "Upscaling" },
		{ "cs.screenshot", "Screenshot" },
		{ "cs.hdr", "HDRDisplay" },
		{ "cs.effects11", "Effects11" },
		{ "cs.e11-rays", "Effects11" },
		{ "cs.volumetric-lighting", "VolumetricLighting" },
		{ "cs.volumetric-shadows", "VolumetricShadows" },
		{ "cs.llf", "LightLimitFix" },
		{ "cs.dyncubemaps", "DynamicCubemaps" },
		{ "cs.subsurface", "SubsurfaceScattering" },
		{ "cs.skylighting", "Skylighting" },
		{ "cs.exp-height-fog", "ExponentialHeightFog" },
		{ "cs.view-atmosphere", "ViewAtmosphere" },
		{ "cs.ssgi", "ScreenSpaceGI" },
		{ "cs.screen-space-shadows", "ScreenSpaceShadows" },
		{ "cs.cloud-shadows", "CloudShadows" },
		{ "cs.terrain-blending", "TerrainBlending" },
		{ "cs.terrain-shadows", "TerrainShadows" },
		{ "cs.emat", "ExtendedMaterials" },
		{ "cs.ibl", "ImageBasedLighting" },
		{ "cs.physical-sky", "PhysicalSky" },
		{ "cs.grass-collision", "GrassCollision" },
		{ "cs.texstream", "TextureStreaming" },
		{ "cs.dclf", "DrawcallLimitFix" },
		{ "cs.water", "DrawcallLimitFix" },
		{ "cs.precipitation", "DrawcallLimitFix" },
		{ "cs.real-rain", "RealRain" },
		{ "cs.blood-splatter", "DrawcallLimitFix" },
		{ "cs.shadow-mask", "DrawcallLimitFix" },
		{ "cs.sky", "DrawcallLimitFix" },
		{ "cs.menu-scenes", "DrawcallLimitFix" },
	};
	for (const auto& [client, feature] : kClients)
		if (a_name.starts_with(client) && (a_name.size() == client.size() || a_name[client.size()] == '.'))
			return feature;
	return nullptr;
}

std::string RenderGraphRuntime::SegmentName(Segment a_segment)
{
	return a_segment < Segment::Count ? std::string(Impl::SegmentLabel(a_segment)) : std::string("(no segment)");
}

double RenderGraphRuntime::GpuMillisecondsPerTick() const
{
	const auto statistics = impl && impl->graphRuntime ? impl->graphRuntime->Statistics() : nullptr;
	return statistics ? statistics->GetGpuTicksToMilliseconds() : 0.0;
}

std::uint64_t RenderGraphRuntime::TakeSubmittedSegments()
{
	return impl ? std::exchange(impl->submittedSegments, std::uint64_t{ 0 }) : 0;
}

void RenderGraphRuntime::PollEpochFailures()
{
	if (!IsActive())
		return;
	try {
		(void)impl->host->PollEpochFailures();
	} catch (const std::exception& e) {
		FaultIsFatal(fmt::format("the epochs' failures could not be read ({})", e.what()));
	}
}

bool RenderGraphRuntime::GuardedBuild(const std::function<bool()>& a_build)
{
	FrameAnchors::BeforeGpuWork("a build point");
	try {
		return a_build();
	} catch (const std::exception& e) {
		FaultIsFatal(fmt::format("a build failed ({})", e.what()));  // nothing of the graph runs from here
	}
}

bool RenderGraphRuntime::BuildIfRequested(std::string_view a_caller)
{
	return IsActive() && GuardedBuild([&] { return impl->builds->Poll(a_caller); });
}

bool RenderGraphRuntime::BuildSetupGraphs(std::string_view a_caller)
{
	return IsActive() && GuardedBuild([&] { return impl->builds->BuildSetupGraphs(a_caller); });
}

void RenderGraphRuntime::OnEpochFailed(std::uint32_t a_epoch, const std::string& a_error)
{
	if (a_epoch >= static_cast<std::uint32_t>(Segment::Count))
		FaultIsFatal(a_error);
	FaultIsFatal(fmt::format("{} failed ({})", Impl::SegmentLabel(static_cast<Segment>(a_epoch)), a_error));
}

bool RenderGraphRuntime::ExecuteEpoch(Segment a_segment, const std::function<void(org::RenderGraph&)>& a_beforePrepare,
	std::shared_ptr<const void> a_resourceOwner)
{
	ZoneScopedN("CS.ORG.ExecuteEpoch");
	if (!IsActive())
		return false;
	// The stages that commit first and this epoch go to the submission thread as one group, so they can share a vkQueueSubmit.
	std::optional<org::GraphHost::SubmissionGroup> submissionGroup;
	if (QueuesSubmissions())
		submissionGroup.emplace(*impl->host);
	FrameAnchors::BeforeGpuWork("another epoch", static_cast<std::uint32_t>(a_segment));
	ZoneText(Impl::SegmentLabel(a_segment), std::strlen(Impl::SegmentLabel(a_segment)));
	// Undeclared accesses made on this thread meanwhile name this epoch.
	RenderGraph::UndeclaredAccess::EpochScope undeclaredScope(Impl::SegmentLabel(a_segment));
	try {
		// Only until the first present may an epoch build at its submission.
		if (RenderGraph::Builds::Steady() && !impl->host->Graph(EpochOf(a_segment)) && !impl->host->EpochFailed(EpochOf(a_segment)))
			FaultIsFatal(fmt::format("{} has no graph at its submission after the first present", Impl::SegmentLabel(a_segment)));
		std::function<void(org::RenderGraph&)> beforePrepare;
		if (a_beforePrepare) {
			beforePrepare = [&](org::RenderGraph& a_graph) {
				if (epochCommitHook)  // other modules' work in this epoch's graph goes first
					epochCommitHook(a_segment);
				a_beforePrepare(a_graph);
			};
		}
		impl->host->SubmitEpoch(EpochOf(a_segment), beforePrepare, a_resourceOwner);
		GpuTimingSource::OnEpochSubmitted(impl->host->LastHostFrame(), a_segment);
		impl->submittedSegments |= std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment);
		return true;
	} catch (const org::EpochCopiesBusyError& e) {
		// A revision-driven epoch ran more often since Present than it has published copies. A stage's caller makes it fatal, a DCLF site leaves its
		// draws out.
		Diagnostics::History::Note(Diagnostics::History::Kind::Skipped, Impl::SegmentLabel(a_segment), "every published copy was busy");
		if (const std::uint64_t bit = std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_segment); !(impl->copiesBusyLogged & bit)) {
			impl->copiesBusyLogged |= bit;
			logger::info("[ORG] {} ran more than its {} published copies in one frame; runs past them are skipped until the next Present", Impl::SegmentLabel(a_segment),
				e.copies);
		}
		return false;
	} catch (const std::exception& e) {
		logger::error("[ORG] host state at the failure: {}", impl->host->DescribeAsyncState());
		FaultIsFatal(fmt::format("{} failed ({})", Impl::SegmentLabel(a_segment), e.what()));
	}
}
