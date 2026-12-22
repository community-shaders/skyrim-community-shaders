// RenderGraphRuntime's GPU timings: ORG's pass timestamps read back per completed epoch, aggregated per segment for the
// profiler and the menu, and the timestamp dump.
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraphRuntimeInternal.h"
#include "State.h"

namespace
{
	// RequestTimestampDump's: the completed epochs still to dump.
	std::atomic<int> timestampDumps{ 0 };
}

void RenderGraphRuntime::Impl::Aggregate(CompletedEpoch& a_epoch)
{
	++completedFrames;
	if (captureTiming.load(std::memory_order_relaxed))
		Capture(a_epoch);
	if (a_epoch.timestampFrame)
		GpuCounters::Timestamps::Completed(a_epoch.timestampFrame, std::move(a_epoch.ranges));
	if (a_epoch.segment >= kSegments)
		return;
	const auto epochSegment = static_cast<Segment>(a_epoch.segment);
	std::vector<std::string> reported;
	// Leave out passes with nothing to do, which cost a few microseconds of empty timestamps.
	const auto report = [&](const std::string& a_pass, double a_ms) {
		if (!globals::profiler || a_ms < kProfilerMinPassMs)
			return;
		auto name = ProfilerName(epochSegment, a_pass);
		globals::profiler->AddExternalSample(name, static_cast<float>(a_ms), a_epoch.renderFrame);
		reported.push_back(std::move(name));
	};
	for (const auto& completed : a_epoch.otherQueuePasses)
		report(completed.name + " [compute]", completed.inclusiveMs);
	if (!a_epoch.timed)
		return;
	auto& segmentTime = segmentTimes[a_epoch.segment];
	for (const auto& completed : a_epoch.passes) {
		auto& pass = segmentTime.passes[completed.name];
		pass.inclusiveMs += completed.inclusiveMs;
		pass.exclusiveMs += completed.exclusiveMs;
		report(completed.name, completed.exclusiveMs);
	}
	segmentTime.spanMs += a_epoch.spanMs;
	++segmentTime.epochs;
	++timedEpochs;
	if (globals::profiler) {
		auto& absent = profiledPasses[a_epoch.segment];
		for (auto& [name, epochs] : absent)
			if (++epochs > kStoppedEpochs)
				globals::profiler->MarkPassSkipped(name);
		std::erase_if(absent, [](const auto& a_entry) { return a_entry.second > kForgottenEpochs; });
		for (auto& name : reported)
			absent.insert_or_assign(std::move(name), 0u);
	}
}

void RenderGraphRuntime::Impl::TakeCompletedEpochs()
{
	if (!completedPublished.load(std::memory_order_acquire))
		return;
	completedPublished.store(false, std::memory_order_relaxed);
	if (auto batch = completedInbox.exchange(nullptr, std::memory_order_acq_rel))
		for (auto& epoch : *batch)
			Aggregate(epoch);
}

void RenderGraphRuntime::Impl::OnCompletedFrame(std::uint64_t a_frameNumber, const org::runtime::IStatisticsService& a_stats)
{
	GpuTimingSource::OnCompletedFrame(a_frameNumber, a_stats);
	// The frame clock's gpuCompleted: the begin frame of the epoch that completed.
	RenderGraphRuntime::NoteGpuCompleted(frameGameFrames[a_frameNumber % kSegmentRing].load(std::memory_order_acquire));
	CompletedEpoch epoch;
	epoch.renderFrame = frameRenderFrames[a_frameNumber % kSegmentRing].load(std::memory_order_acquire);
	ReadCompletedEpoch(a_frameNumber, a_stats, epoch);
	hostPending.push_back(std::move(epoch));
	std::shared_ptr<std::vector<CompletedEpoch>> expected;
	auto batch = std::make_shared<std::vector<CompletedEpoch>>(std::move(hostPending));
	if (!completedInbox.compare_exchange_strong(expected, batch, std::memory_order_acq_rel))
		hostPending = std::move(*batch);  // not taken yet: publish with the next one
	else {
		hostPending.clear();
		completedPublished.store(true, std::memory_order_release);
	}
}

void RenderGraphRuntime::Impl::ReadCompletedEpoch(std::uint64_t a_frameNumber, const org::runtime::IStatisticsService& a_stats, CompletedEpoch& a_out)
{
	const auto segmentIndex = static_cast<std::size_t>(frameSegments[a_frameNumber % kSegmentRing].load(std::memory_order_acquire));
	a_out.segment = segmentIndex;
	a_out.timestampFrame = frameTimestampFrames[a_frameNumber % kSegmentRing].exchange(0, std::memory_order_acq_rel);
	// Every timestamp pair the run's completion read: the graph's per-frame passes (the shared pool, graphics queue)
	// and the recordings kept across frames (their own queries, every queue, and their barrier batches).
	const auto& timestamps = a_stats.GetCompletedTimestamps();
	const double toMs = a_stats.GetGpuTicksToMilliseconds();
	if (toMs > 0.0)
		msPerTick.store(toMs, std::memory_order_relaxed);
	// The first three host frames, three more while a timestamp trace collects, and one in every 8192 for the steady state.
	static std::uint32_t described = 0;
	if (described < 3 || (a_out.timestampFrame && described < 6) || a_frameNumber % 8192 == 0) {
		++described;
		std::size_t replayed = 0, otherQueue = 0, barriers = 0;
		for (const auto& timestamp : timestamps) {
			replayed += timestamp.replayed;
			otherQueue += timestamp.queueKind != rhi::QueueKind::Graphics;
			barriers += timestamp.kind == org::runtime::TimestampRangeKind::Barrier;
		}
		logger::info("[ORG] completed frame {}: {} timestamp pairs read back ({} from kept recordings, {} on other queues, {} barrier batches), {:.6f} ms per tick",
			a_frameNumber, timestamps.size(), replayed, otherQueue, barriers, toMs);
	}
	// RequestTimestampDump logs each graphics range of every epoch in GPU order.
	if (timestampDumps.load(std::memory_order_relaxed) > 0 && timestampDumps.fetch_sub(1, std::memory_order_relaxed) > 0) {
		std::vector<const org::runtime::CompletedTimestamp*> sorted;
		for (const auto& timestamp : timestamps)
			if (timestamp.queueKind == rhi::QueueKind::Graphics && timestamp.beginTick)
				sorted.push_back(&timestamp);
		std::ranges::sort(sorted, [](auto* a, auto* b) { return a->beginTick < b->beginTick || (a->beginTick == b->beginTick && a->endTick < b->endTick); });
		const std::uint64_t origin = sorted.empty() ? 0 : sorted.front()->beginTick;
		logger::info("[TSDUMP] frame {} ({}): {} graphics ranges of {} timestamp pairs", a_frameNumber,
			segmentIndex < kSegments ? SegmentLabel(static_cast<Segment>(segmentIndex)) : "no fragment source's", sorted.size(), timestamps.size());
		for (const auto* t : sorted)
			logger::info("[TSDUMP] {:10.2f} {:10.2f} {:8.2f} k{} r{} o{} {}", double(t->beginTick - origin) * toMs * 1000.0,
				double(t->endTick - origin) * toMs * 1000.0, double(t->endTick - t->beginTick) * toMs * 1000.0, static_cast<int>(t->kind),
				t->replayed ? 1 : 0, t->occurrence, t->name);
	}
	if (segmentIndex >= kSegments)
		return;
	if (a_out.timestampFrame) {
		a_out.ranges.reserve(timestamps.size());
		for (const auto& timestamp : timestamps) {
			GpuCounters::Timestamps::Range range;
			range.name = std::string(timestamp.name);
			range.queue = timestamp.queueKind == rhi::QueueKind::Graphics ? GpuCounters::Timestamps::Queue::Graphics :
			              timestamp.queueKind == rhi::QueueKind::Compute  ? GpuCounters::Timestamps::Queue::Compute :
			                                                                GpuCounters::Timestamps::Queue::Copy;
			range.barrier = timestamp.kind == org::runtime::TimestampRangeKind::Barrier;
			range.nested = timestamp.kind == org::runtime::TimestampRangeKind::Sub;
			range.replayed = timestamp.replayed;
			range.us = timestamp.milliseconds * 1000.0;
			range.beginTick = timestamp.beginTick;
			range.endTick = timestamp.endTick;
			range.usPerTick = toMs * 1000.0;
			a_out.ranges.push_back(std::move(range));
		}
	}
	struct Sample
	{
		std::string_view name;
		std::uint64_t begin;
		std::uint64_t end;
	};
	std::vector<Sample> samples;
	const bool capture = captureTiming.load(std::memory_order_relaxed);
	for (const auto& timestamp : timestamps) {
		// A capture keeps the graphics queue's sub-ranges and barrier batches too.
		if (capture && timestamp.queueKind == rhi::QueueKind::Graphics && timestamp.beginTick && timestamp.endTick >= timestamp.beginTick) {
			if (timestamp.kind == org::runtime::TimestampRangeKind::Sub)
				a_out.subPasses.push_back({ std::string(timestamp.name), timestamp.milliseconds, timestamp.milliseconds, double(timestamp.beginTick) * toMs });
			else if (timestamp.kind == org::runtime::TimestampRangeKind::Barrier)
				a_out.barriers.push_back({ std::string(timestamp.name), timestamp.milliseconds, timestamp.milliseconds, double(timestamp.beginTick) * toMs });
		}
		if (timestamp.kind != org::runtime::TimestampRangeKind::Pass || !timestamp.beginTick || timestamp.endTick < timestamp.beginTick)
			continue;
		if (timestamp.queueKind == rhi::QueueKind::Graphics)
			samples.push_back({ timestamp.name, timestamp.beginTick, timestamp.endTick });
		else
			a_out.otherQueuePasses.push_back({ std::string(timestamp.name), timestamp.milliseconds, timestamp.milliseconds, double(timestamp.beginTick) * toMs });
	}
	if (samples.empty() || toMs <= 0.0)
		return;
	std::sort(samples.begin(), samples.end(), [](const Sample& a, const Sample& b) { return a.begin < b.begin; });
	std::uint64_t previousEnd = samples.front().begin;
	for (const auto& sample : samples) {
		CompletedPass pass{ std::string(sample.name) };
		pass.inclusiveMs = double(sample.end - sample.begin) * toMs;
		pass.beginMs = double(sample.begin) * toMs;
		const std::uint64_t from = (std::max)(previousEnd, sample.begin);
		pass.exclusiveMs = sample.end > from ? double(sample.end - from) * toMs : 0.0;
		previousEnd = (std::max)(previousEnd, sample.end);
		a_out.passes.push_back(std::move(pass));
	}
	a_out.spanMs = double(previousEnd - samples.front().begin) * toMs;
	a_out.timed = true;
}

const char* RenderGraphRuntime::Impl::PassFeature(std::string_view a_pass)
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
		{ "cs.decals", "DrawcallLimitFix" },
		{ "cs.blood-splatter", "DrawcallLimitFix" },
		{ "cs.shadow-mask", "DrawcallLimitFix" },
		{ "cs.sky", "DrawcallLimitFix" },
		{ "cs.menu-scenes", "DrawcallLimitFix" },
	};
	for (const auto& [client, feature] : kClients)
		if (a_pass.starts_with(client) && (a_pass.size() == client.size() || a_pass[client.size()] == '.'))
			return feature;
	return nullptr;
}

std::string RenderGraphRuntime::Impl::ProfilerName(Segment a_segment, const std::string& a_pass)
{
	switch (a_segment) {
	case Segment::ZPrepass:
		return "DrawcallLimitFix::Z-prepass / " + a_pass;
	case Segment::MainOpaque:
		return "DrawcallLimitFix::Main opaque / " + a_pass;
	case Segment::ShadowView:
		return "DrawcallLimitFix::Shadow views / " + a_pass;
	case Segment::SkyOcclusion:
		return "DrawcallLimitFix::Skylighting occlusion / " + a_pass;
	case Segment::Reflection:
		return "DrawcallLimitFix::Reflection faces / " + a_pass;
	case Segment::Forward:
		return "DrawcallLimitFix::Forward / " + a_pass;
	case Segment::FirstPersonDepth:
		return "DrawcallLimitFix::First-person depth / " + a_pass;
	case Segment::FirstPerson:
		return "DrawcallLimitFix::First person / " + a_pass;
	case Segment::WaterMask:
		return "DrawcallLimitFix::Water mask / " + a_pass;
	case Segment::WaterSurface:
		return "DrawcallLimitFix::Water surface / " + a_pass;
	case Segment::TerrainBake:
		return "DrawcallLimitFix::Terrain bake / " + a_pass;
	default:
		if (const auto* anchor = FrameAnchors::NamesOf(static_cast<std::uint32_t>(a_segment))) {
			// "FrameAnchors::Tonemap / " becomes "PostProcessing::Tonemap / " for a Post Processing pass.
			const std::string_view profiler = anchor->profiler;
			const auto separator = profiler.find("::");
			if (const char* feature = PassFeature(a_pass); feature && separator != std::string_view::npos)
				return std::format("{}::{}{}", feature, profiler.substr(separator + 2), a_pass);
			return anchor->profiler + a_pass;
		}
		break;
	}
	return "RenderGraph::" + a_pass;
}

void RenderGraphRuntime::Impl::MarkEpoch(std::uint64_t a_hostFrame, Segment a_segment)
{
	const std::uint64_t timestampFrame = GpuCounters::Timestamps::Collecting() ? GpuCounters::Timestamps::CurrentFrame() + 1 : 0;
	frameTimestampFrames[a_hostFrame % kSegmentRing].store(timestampFrame, std::memory_order_release);
	frameSegments[a_hostFrame % kSegmentRing].store(a_segment, std::memory_order_release);
	frameGameFrames[a_hostFrame % kSegmentRing].store(RenderGraph::FrameClock::BeginFrame(), std::memory_order_release);
	frameRenderFrames[a_hostFrame % kSegmentRing].store(globals::state->frameCountAtomic.load(std::memory_order_relaxed), std::memory_order_release);
	if (timestampFrame)
		GpuCounters::Timestamps::Submitted(timestampFrame);
	GpuTimingSource::OnEpochSubmitted(a_hostFrame, SegmentLabel(a_segment));
}

void RenderGraphRuntime::ReportGpuTimings(std::uint32_t a_frames, bool a_log)
{
	if (!impl || !a_frames)
		return;
	impl->TakeCompletedEpochs();
	const double frames = double(a_frames);
	std::string summary;
	if (a_log)
		logger::info("[ORG] GPU time from ORG's pass timestamps, ms per frame over {} frames ({} epochs read back, {} completed):", a_frames, impl->timedEpochs, impl->completedFrames);
	for (std::size_t s = 0; s < Impl::kSegments; ++s) {
		auto& segmentTime = impl->segmentTimes[s];
		if (!segmentTime.epochs)
			continue;
		const char* label = Impl::SegmentLabel(static_cast<Segment>(s));
		std::vector<std::pair<std::string, Impl::PassTime>> passes(segmentTime.passes.begin(), segmentTime.passes.end());
		std::sort(passes.begin(), passes.end(), [](const auto& a, const auto& b) { return a.second.exclusiveMs > b.second.exclusiveMs; });
		double exclusiveTotal = 0.0;
		std::string detail;
		for (const auto& [name, time] : passes) {
			exclusiveTotal += time.exclusiveMs;
			// Every epoch runs every pass; the ones with nothing to do in this segment cost ~nothing.
			if (time.exclusiveMs / frames >= 0.005)
				detail += fmt::format("{}{} {:.3f} ({:.3f} incl)", detail.empty() ? "" : ", ", name, time.exclusiveMs / frames, time.inclusiveMs / frames);
		}
		if (a_log)
			logger::info("[ORG]   {}: {:.3f} ms span, {:.3f} ms in passes, {:.1f} epochs/frame; by pass (exclusive): {}",
				label, segmentTime.spanMs / frames, exclusiveTotal / frames, segmentTime.epochs / frames, detail.empty() ? "-" : detail);
		summary += fmt::format("{}{}: {:.3f} ms/frame ({:.1f} epochs/frame)", summary.empty() ? "" : "\n", label, segmentTime.spanMs / frames, segmentTime.epochs / frames);
		segmentTime = {};
	}
	impl->timedEpochs = 0;
	impl->completedFrames = 0;
	gpuTimingSummary = std::move(summary);
}

void RenderGraphRuntime::Impl::Capture(const CompletedEpoch& a_epoch)
{
	if (a_epoch.timed && a_epoch.renderFrame > captureFromRenderFrame && a_epoch.segment < captureReadySegments.size())
		captureReadySegments[a_epoch.segment] = true;
	if (capturedEpochs.size() >= kMaxCapturedEpochs || (!a_epoch.timed && a_epoch.otherQueuePasses.empty()))
		return;
	CapturedEpoch captured;
	captured.renderFrame = a_epoch.renderFrame;
	captured.segment = a_epoch.segment < kSegments ? static_cast<Segment>(a_epoch.segment) : Segment::Count;
	captured.spanMs = a_epoch.spanMs;
	captured.timed = a_epoch.timed;
	captured.passes.reserve(a_epoch.passes.size() + a_epoch.subPasses.size() + a_epoch.barriers.size() + a_epoch.otherQueuePasses.size());
	const auto add = [&](const std::vector<CompletedPass>& a_passes, CapturedPass::Kind a_kind) {
		for (const auto& pass : a_passes)
			captured.passes.push_back({ pass.name, pass.inclusiveMs, pass.exclusiveMs, a_kind, pass.beginMs });
	};
	add(a_epoch.passes, CapturedPass::Kind::Pass);
	add(a_epoch.subPasses, CapturedPass::Kind::Sub);
	add(a_epoch.barriers, CapturedPass::Kind::Barrier);
	add(a_epoch.otherQueuePasses, CapturedPass::Kind::OtherQueue);
	capturedEpochs.push_back(std::move(captured));
}

void RenderGraphRuntime::BeginCaptureTiming()
{
	if (!impl)
		return;
	impl->captureReadySegments.assign(Impl::kSegments, false);
	impl->capturedEpochs.clear();
	impl->captureFromRenderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0;
	impl->captureTiming.store(true, std::memory_order_relaxed);
	logger::info("[ORG] a diagnostic capture times every epoch's passes");
}

void RenderGraphRuntime::EndCaptureTiming()
{
	if (!impl || !impl->captureTiming.exchange(false, std::memory_order_relaxed))
		return;
	impl->capturedEpochs.clear();
	impl->capturedEpochs.shrink_to_fit();
	impl->captureReadySegments.clear();
}

bool RenderGraphRuntime::CaptureTimingReady(Segment a_segment) const
{
	const auto index = static_cast<std::size_t>(a_segment);
	return impl && index < impl->captureReadySegments.size() && impl->captureReadySegments[index];
}

bool RenderGraphRuntime::CaptureTimingReady() const
{
	return impl && std::find(impl->captureReadySegments.begin(), impl->captureReadySegments.end(), true) != impl->captureReadySegments.end();
}

bool RenderGraphRuntime::SubmittedSince(std::uint32_t a_epoch, std::uint64_t a_renderFrame) const
{
	for (std::size_t i = 0; impl && i < Impl::kSegmentRing; ++i)
		// Frame zero is a slot no submission used.
		if (const auto frame = impl->frameRenderFrames[i].load(std::memory_order_acquire); frame && frame >= a_renderFrame &&
																						   EpochOf(impl->frameSegments[i].load(std::memory_order_acquire)) == a_epoch)
			return true;
	return false;
}

std::vector<RenderGraphRuntime::CapturedEpoch> RenderGraphRuntime::TakeCapturedEpochs()
{
	if (!impl || !impl->captureTiming.load(std::memory_order_relaxed))
		return {};
	impl->TakeCompletedEpochs();
	return std::exchange(impl->capturedEpochs, {});
}

std::string RenderGraphRuntime::SegmentName(Segment a_segment)
{
	return a_segment < Segment::Count ? std::string(Impl::SegmentLabel(a_segment)) : std::string("(no segment)");
}

double RenderGraphRuntime::GpuMillisecondsPerTick() const
{
	return impl ? impl->msPerTick.load(std::memory_order_relaxed) : 0.0;
}

void RenderGraphRuntime::RequestTimestampDump(std::uint32_t a_epochs)
{
	timestampDumps.store(static_cast<int>(a_epochs), std::memory_order_relaxed);
}
