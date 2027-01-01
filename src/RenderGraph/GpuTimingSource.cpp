// GPU timings per present, and what the profiler, a diagnostic capture and the event timers make of them.

#include "RenderGraph/GpuTimingSource.h"

#include "Globals.h"
#include "Profiler.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "State.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <map>
#include <tuple>
#include <utility>

namespace GpuTimingSource
{
	namespace
	{
		using org::services::host::Epoch;
		using org::services::host::QueueTimes;
		using org::services::host::TimesOf;
		using Segment = RenderGraphRuntime::Segment;

		constexpr std::size_t kSegments = static_cast<std::size_t>(Segment::Count);
		constexpr double kMinLoggedMs = 0.003;    // average ms a frame
		constexpr double kProfilerMinMs = 0.003;  // passes with nothing to do cost a few microseconds

		struct Totals
		{
			Queue queue = Queue::Graphics;
			RangeKind kind = RangeKind::Pass;
			double inclusive = 0.0;
			double self = 0.0;
			std::uint64_t count = 0;

			void Add(double a_inclusive, double a_self)
			{
				inclusive += a_inclusive;
				self += a_self;
				++count;
			}
		};

		struct TotalsByName
		{
			std::vector<std::string> names;  // in the order first seen
			std::map<std::tuple<std::string, Queue, RangeKind>, std::size_t> index;
			std::vector<Totals> totals;

			Totals& Of(const std::string& a_name, Queue a_queue, RangeKind a_kind)
			{
				const auto [at, inserted] = index.try_emplace({ a_name, a_queue, a_kind }, names.size());
				if (inserted) {
					names.push_back(a_name);
					totals.push_back({ a_queue, a_kind });
				}
				return totals[at->second];
			}
		};

		/** @brief Frames logged as one block. */
		struct Window
		{
			std::uint64_t firstPresent = 0;
			std::string label;  // "-" is not logged
		};

		/** @brief The event timers' graph view. */
		struct Events
		{
			std::uint32_t interval = 0;
			TotalsByName ranges;
			TotalsByName stages;  // per stage and queue
			std::array<double, 3> busyMs{};
			double graphicsSpanMs = 0.0;
			std::uint32_t frames = 0;
			std::uint64_t dropped = 0;
			std::vector<Window> windows{ Window{} };  // the first is the interval's
			std::size_t window = 0;                   // the one the frames now belong to
			std::chrono::steady_clock::time_point windowBegin{};
		};

		struct Capture
		{
			bool on = false;
			std::uint64_t fromRenderFrame = 0;  // epochs submitted after it count toward readiness
			std::array<bool, kSegments> ready{};
			std::vector<CapturedEpoch> epochs;
			static constexpr std::size_t kMaxEpochs = 1u << 16;  // between two takes; the rest are dropped
		};

		/** @brief The render owner's, but for what the collector takes from other threads. */
		struct State
		{
			org::services::host::PresentTimings timings;
			Events events;
			Capture capture;
			std::uint32_t dumps = 0;  // epochs still to dump
		};

		State& Get()
		{
			static auto& state = *new State;  // the host's thread may report completions until the process ends
			return state;
		}

		// "<Feature>::<segment> / <pass>", under the feature the pass's client belongs to. The profiler and the menu's cost chip group by it.
		std::string ProfilerName(Segment a_segment, const std::string& a_pass)
		{
			static constexpr std::pair<Segment, const char*> kSceneRenderer[] = {
				{ Segment::ZPrepass, "Z-prepass" },
				{ Segment::MainOpaque, "Main opaque" },
				{ Segment::ShadowView, "Shadow views" },
				{ Segment::Forward, "Forward" },
				{ Segment::FirstPerson, "First person" },
				{ Segment::TerrainBake, "Terrain bake" },
			};
			for (const auto& [segment, label] : kSceneRenderer)
				if (segment == a_segment)
					return std::format("DrawcallLimitFix::{} / {}", label, a_pass);
			const auto* anchor = FrameAnchors::NamesOf(static_cast<std::uint32_t>(a_segment));
			if (!anchor)
				return "RenderGraph::" + a_pass;
			// "FrameAnchors::Tonemap / " becomes "PostProcessing::Tonemap / ".
			const std::string_view profiler = anchor->profiler;
			const auto separator = profiler.find("::");
			if (const char* feature = RenderGraphRuntime::FeatureOf(a_pass); feature && separator != std::string_view::npos)
				return std::format("{}::{}{}", feature, profiler.substr(separator + 2), a_pass);
			return anchor->profiler + a_pass;
		}

		/** @brief Whether a range is a pass on the compute or copy queue. Their ticks stay out of the graphics queue's exclusive times. */
		bool IsOtherQueuePass(const Range& a_range)
		{
			return a_range.queue != Queue::Graphics && a_range.kind == RangeKind::Pass && a_range.Timed();
		}

		/** @brief Adds an epoch's pass times to its present's, by the profiler's names. */
		void Profile(std::vector<Profiler::PassTime>& a_to, const Epoch& a_epoch, const QueueTimes& a_passes)
		{
			const auto add = [&](const std::string& a_pass, double a_ms) {
				if (a_ms >= kProfilerMinMs)
					a_to.push_back({ ProfilerName(static_cast<Segment>(a_epoch.id), a_pass), static_cast<float>(a_ms) });
			};
			for (const auto& range : a_epoch.ranges)
				if (IsOtherQueuePass(range))
					add(range.name + " [compute]", range.ms);
			for (const auto& pass : a_passes.items)
				add(pass.range->name, pass.selfMs);
		}

		void CaptureEpoch(Capture& a_capture, const Epoch& a_epoch, const QueueTimes& a_passes, double a_msPerTick)
		{
			CapturedEpoch captured{ .renderFrame = a_epoch.ownerFrame, .segment = static_cast<Segment>(a_epoch.id), .spanMs = a_passes.spanMs };
			const auto add = [&](const Range& a_range, double a_exclusiveMs, CapturedPass::Kind a_kind) {
				captured.passes.push_back({ a_range.name, a_range.ms, a_exclusiveMs, a_kind, static_cast<double>(a_range.beginTick) * a_msPerTick });
			};
			for (const auto& pass : a_passes.items)
				add(*pass.range, pass.selfMs, CapturedPass::Kind::Pass);
			for (const auto& [kind, as] : { std::pair{ RangeKind::Sub, CapturedPass::Kind::Sub }, std::pair{ RangeKind::Barrier, CapturedPass::Kind::Barrier } })
				for (const auto& range : a_epoch.ranges)
					if (range.queue == Queue::Graphics && range.kind == kind && range.Timed())
						add(range, range.ms, as);
			bool otherQueue = false;
			for (const auto& range : a_epoch.ranges)
				if (IsOtherQueuePass(range)) {
					add(range, range.ms, CapturedPass::Kind::OtherQueue);
					otherQueue = true;
				}
			const bool timed = !a_passes.items.empty();
			if (timed && a_epoch.ownerFrame > a_capture.fromRenderFrame)
				a_capture.ready[a_epoch.id] = true;
			if ((timed || otherQueue) && a_capture.epochs.size() < Capture::kMaxEpochs)
				a_capture.epochs.push_back(std::move(captured));
		}

		void Dump(const Epoch& a_epoch, double a_msPerTick)
		{
			std::vector<const Range*> sorted;
			for (const auto& range : a_epoch.ranges)
				if (range.queue == Queue::Graphics && range.beginTick)
					sorted.push_back(&range);
			std::ranges::sort(sorted, [](auto* a, auto* b) { return a->beginTick < b->beginTick || (a->beginTick == b->beginTick && a->endTick < b->endTick); });
			const std::uint64_t origin = sorted.empty() ? 0 : sorted.front()->beginTick;
			const auto us = [&](std::uint64_t a_ticks) { return static_cast<double>(a_ticks) * a_msPerTick * 1000.0; };
			logger::info("[TSDUMP] frame {} ({}): {} graphics ranges of {} timestamp pairs", a_epoch.hostFrame,
				RenderGraphRuntime::SegmentName(static_cast<Segment>(a_epoch.id)), sorted.size(), a_epoch.ranges.size());
			for (const auto* range : sorted)
				logger::info("[TSDUMP] {:10.2f} {:10.2f} {:8.2f} k{} r{} o{} {}", us(range->beginTick - origin), us(range->endTick - origin),
					us(range->endTick - range->beginTick), static_cast<int>(range->kind), range->replayed ? 1 : 0, range->occurrence, range->name);
		}

		const char* QueueName(Queue a_queue)
		{
			switch (a_queue) {
			case Queue::Compute:
				return "compute";
			case Queue::Copy:
				return "copy";
			default:
				return "graphics";
			}
		}

		void ResetEvents(Events& a_events)
		{
			for (auto* byName : { &a_events.ranges, &a_events.stages })
				for (auto& total : byName->totals)
					total = { total.queue, total.kind };
			a_events.busyMs = {};
			a_events.graphicsSpanMs = 0.0;
			a_events.frames = 0;
			a_events.dropped = 0;
		}

		void LogEvents(Events& a_events)
		{
			const double frames = std::max(1u, a_events.frames);
			const auto& label = a_events.windows[a_events.window].label;
			std::string text = fmt::format(
				"[GpuEvents] graph {}{} frames ({} given up incomplete): graphics queue {:.2f} ms from the first graph range to the last, {:.2f} ms in graph ranges; "
				"compute queue {:.2f} ms, copy queue {:.2f} ms in graph ranges; per frame, inclusive / self ms, calls:",
				label.empty() ? std::string{} : fmt::format("window '{}': ", label), a_events.frames, a_events.dropped, a_events.graphicsSpanMs / frames,
				a_events.busyMs[0] / frames, a_events.busyMs[1] / frames, a_events.busyMs[2] / frames);
			double stageSelf = 0.0;
			for (std::size_t i = 0; i < a_events.stages.names.size(); ++i) {
				const auto& total = a_events.stages.totals[i];
				if (!total.count)
					continue;
				stageSelf += total.queue == Queue::Graphics ? total.self : 0.0;
				text += fmt::format("\n    stage {:>6.3f} {:>6.3f} {:>5.1f}  [{}] {}", total.inclusive / frames, total.self / frames,
					static_cast<double>(total.count) / frames, QueueName(total.queue), a_events.stages.names[i]);
			}
			text += fmt::format("\n    stages on the graphics queue, self: {:.3f} ms a frame", stageSelf / frames);
			for (std::size_t i = 0; i < a_events.ranges.names.size(); ++i) {
				const auto& total = a_events.ranges.totals[i];
				if (total.inclusive / frames < kMinLoggedMs)
					continue;
				text += fmt::format("\n    {:>6.2f} {:>6.2f} {:>5.1f}  {}[{}{}] {}", total.inclusive / frames, total.self / frames, static_cast<double>(total.count) / frames,
					total.kind == RangeKind::Sub ? "  " : "", QueueName(total.queue), total.kind == RangeKind::Barrier ? " barriers" : "", a_events.ranges.names[i]);
			}
			logger::info("{}", text);
			ResetEvents(a_events);
		}

		void AddEventFrame(Events& a_events, const Frame& a_frame)
		{
			for (const auto queue : { Queue::Graphics, Queue::Compute, Queue::Copy }) {
				// Sub-ranges sit inside their pass's range, so they stay out of the queue's walk.
				const auto addSubRange = [&](const Range& a_range) {
					if (a_range.queue == queue && a_range.kind == RangeKind::Sub && a_range.Timed())
						a_events.ranges.Of(a_range.name, queue, a_range.kind).Add(a_range.ms, a_range.ms);
				};
				for (const auto& epoch : a_frame.epochs)
					std::ranges::for_each(epoch.ranges, addSubRange);
				std::ranges::for_each(a_frame.external, addSubRange);
				const auto times = TimesOf(a_frame.epochs, queue, { RangeKind::Pass, RangeKind::Barrier, RangeKind::List }, a_frame.msPerTick);
				for (const auto& item : times.items) {
					a_events.ranges.Of(item.range->name, queue, item.range->kind).Add(item.range->ms, item.selfMs);
					const auto stage = RenderGraphRuntime::SegmentName(static_cast<Segment>(item.epoch->id)) + (queue == Queue::Graphics ? "" : " (async)");
					a_events.stages.Of(stage, queue, RangeKind::Pass).Add(item.range->ms, item.selfMs);
				}
				a_events.busyMs[static_cast<std::size_t>(queue)] += times.busyMs;
				if (queue == Queue::Graphics)
					a_events.graphicsSpanMs += times.spanMs;
			}
			++a_events.frames;
		}

		void OnEventFrame(Events& a_events, const Frame& a_frame)
		{
			if (!a_events.interval) {
				a_events.interval = static_cast<std::uint32_t>(std::max<std::uint64_t>(1u, Switches::Number("CS_GPU_EVENT_TIMERS")));
				logger::info("[GpuEvents] GPU event timers: every graph range's GPU time, logged every {} frames", a_events.interval);
			}
			// Frames come in order, so the window before is complete.
			while (a_events.window + 1 < a_events.windows.size() && a_frame.present >= a_events.windows[a_events.window + 1].firstPresent) {
				if (a_events.frames && a_events.windows[a_events.window].label != "-")
					LogEvents(a_events);
				else
					ResetEvents(a_events);
				++a_events.window;
			}
			if (!a_frame.complete) {
				++a_events.dropped;
				return;
			}
			AddEventFrame(a_events, a_frame);
			if (a_events.windows.size() == 1 && a_events.frames >= a_events.interval)
				LogEvents(a_events);
		}
	}

	void OnEpochSubmitted(std::uint64_t a_hostFrame, RenderGraphRuntime::Segment a_segment)
	{
		Get().timings.OnEpochSubmitted(a_hostFrame, static_cast<std::uint32_t>(a_segment), globals::state->frameCountAtomic.load(std::memory_order_relaxed));
	}

	void OnCompletedFrame(std::uint64_t a_hostFrame, const org::runtime::IStatisticsService& a_stats)
	{
		Get().timings.OnCompletedFrame(a_hostFrame, a_stats);
	}

	void OnPresent()
	{
		if (!FrameAnchors::IsRenderOwner())
			return;  // a loading screen's thread presents too
		auto& state = Get();
		std::vector<Profiler::PassTime> profiled;
		const bool profile = globals::profiler && globals::profiler->IsActive();
		for (const auto& frame : state.timings.OnPresent()) {
			for (const auto& epoch : frame.epochs) {
				if (profile || state.capture.on) {
					const auto passes = TimesOf({ &epoch, 1 }, Queue::Graphics, { RangeKind::Pass }, frame.msPerTick);
					if (profile)
						Profile(profiled, epoch, passes);
					if (state.capture.on)
						CaptureEpoch(state.capture, epoch, passes, frame.msPerTick);
				}
				if (state.dumps && epoch.completed) {
					--state.dumps;
					Dump(epoch, frame.msPerTick);
				}
			}
			if (profile && frame.complete)
				globals::profiler->AddFrame(profiled);
			profiled.clear();
			if (Collecting())
				OnEventFrame(state.events, frame);
		}
	}

	void DumpEpochs(std::uint32_t a_epochs)
	{
		Get().dumps = a_epochs;
	}

	bool Collecting()
	{
#if defined(CS_RELEASE_PROFILE)
		return false;
#else
		static const bool collecting = Switches::Number("CS_GPU_EVENT_TIMERS") != 0;
		return collecting;
#endif
	}

	void AddExternalRange(Range a_range)
	{
		if (Collecting())
			Get().timings.AddExternalRange(std::move(a_range));
	}

	void StartWindow(std::string_view a_label)
	{
		auto& events = Get().events;
		const auto now = std::chrono::steady_clock::now();
		const auto present = Get().timings.Presents();
		// The plain frame time, which the timestamps add to, is logged with the timers off too.
		const auto& last = events.windows.back();
		if (const auto presents = present - last.firstPresent; !last.label.empty() && last.label != "-" && presents)
			logger::info("[GpuEvents] frame time of window '{}': {} presents, {:.3f} ms each", last.label, presents,
				std::chrono::duration<double, std::milli>(now - events.windowBegin).count() / static_cast<double>(presents));
		events.windows.push_back({ present, std::string(a_label) });
		events.windowBegin = now;
	}

	void BeginCapture()
	{
		Get().capture = { .on = true, .fromRenderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u };
		logger::info("[ORG] a diagnostic capture times every epoch's passes");
	}

	void EndCapture()
	{
		Get().capture = {};
	}

	bool Capturing()
	{
		return Get().capture.on;
	}

	bool CaptureReady(RenderGraphRuntime::Segment a_segment)
	{
		const auto& ready = Get().capture.ready;
		return a_segment < Segment::Count ? ready[static_cast<std::size_t>(a_segment)] : std::ranges::contains(ready, true);
	}

	std::vector<CapturedEpoch> TakeCapturedEpochs()
	{
		return std::exchange(Get().capture.epochs, {});
	}
}
