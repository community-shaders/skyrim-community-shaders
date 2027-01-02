// frames.csv, a row for each Present of the window, and gpu-passes.csv, the GPU's times of every pass.

#include "SectionsInternal.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/GpuTimingSource.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Clocks.h"
#include "Utils/Format.h"
#include "Utils/FrameTiming.h"

#include <BasicTelemetry/ProcessMemory.h>
#include <ORGModuleServices/Async/LatestSlot.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>
#include <map>

namespace Diagnostics::Sections
{
	namespace
	{
		constexpr std::size_t kMaxFrames = 8192;
		constexpr std::size_t kMaxEpochs = std::size_t(1) << 17;
		// The kernel's and the driver's figures cost calls into them: every so many Presents, carried between.
		constexpr std::uint32_t kSlowEvery = 10;
		// For the GPU's first timed frame. Past it the window starts without one.
		constexpr auto kReadyPatience = std::chrono::seconds(10);
		// For the window's last frames.
		constexpr auto kLastPatience = std::chrono::seconds(3);

		struct GpuTimes
		{
			bool timed = false;                                  // whether the capture asked for them
			std::vector<GpuTimingSource::CapturedEpoch> epochs;  // nothing past kMaxEpochs
			std::uint64_t epochsDropped = 0;
		};
		GpuTimes g_times;

		/** @brief Timing makes the graph record its kept passes again, so the window waits for the first epoch that was timed after it. */
		class GpuTiming final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context&) override
			{
				g_times = {};
				lastFrame = 0;
				lastDeadline.reset();
				GpuTimingSource::BeginCapture();
				g_times.timed = on = true;
			}

			bool Poll(Capture::Context& a_context) override
			{
				if (!on)
					return true;
				if (a_context.Ended())
					return Finish(a_context);
				// These are from before the window.
				(void)GpuTimingSource::TakeCapturedEpochs();
				// The main opaque epoch when the scene renderer draws: its kept recording is the one the switch must have rebuilt.
				const bool ready =
					TheScene().draws && TheScene().draws() ? GpuTimingSource::CaptureReady(RenderGraphRuntime::Segment::MainOpaque) : GpuTimingSource::CaptureReady();
				if (ready)
					a_context.Note("gpu timing", "ok");
				else if (a_context.LastPoll())
					a_context.Note("gpu timing", fmt::format("failed: the GPU finished no epoch timed per pass within {} s of the request; the window started without one",
													 kReadyPatience.count()));
				return ready || a_context.LastPoll();
			}

			void Sample(Capture::Context& a_context) override { Take(a_context); }
			void End(Capture::Context& a_context) override
			{
				Take(a_context);
				lastDeadline = std::chrono::steady_clock::now() + kLastPatience;
			}
			void Cancel() override
			{
				TurnOff();
				g_times = {};
			}
			bool Armed() const override { return on; }

		private:
			void TurnOff()
			{
				if (std::exchange(on, false))
					GpuTimingSource::EndCapture();
			}

			void Take(Capture::Context& a_context)
			{
				const auto inWindow = [&](std::uint64_t a_frame) {
					lastFrame = std::max(lastFrame, a_frame);
					return a_frame >= a_context.Start().renderFrame && (!a_context.Ended() || a_frame <= a_context.End().renderFrame);
				};
				if (on)
					for (auto& epoch : GpuTimingSource::TakeCapturedEpochs()) {
						if (!inWindow(epoch.renderFrame))
							continue;
						if (g_times.epochs.size() < kMaxEpochs)
							g_times.epochs.push_back(std::move(epoch));
						else
							++g_times.epochsDropped;
					}
			}

			/** @brief The window's last frames complete a few frames after it. */
			bool Finish(Capture::Context& a_context)
			{
				Take(a_context);
				const auto last = a_context.End().renderFrame;
				if (lastFrame < last && std::chrono::steady_clock::now() <= *lastDeadline)
					return false;
				if (lastFrame < last)
					a_context.Note("gpu timing/last frames", fmt::format("timed out: the GPU times of frames {} to {} had not arrived", lastFrame + 1, last));
				TurnOff();
				return true;
			}

			bool on = false;
			std::uint64_t lastFrame = 0;  // the latest one the GPU's times came for
			std::optional<std::chrono::steady_clock::time_point> lastDeadline;
		};

		struct SlowFigures
		{
			basic_telemetry::process_memory::Gpu gpu;
			basic_telemetry::process_memory::Process process;
			basic_telemetry::process_memory::GpuClocks clocks;
		};

		/** @brief Reads SlowFigures on a worker, one read at a time: the driver can take a millisecond. */
		struct SlowReader
		{
			void Ask(Luid a_adapter)
			{
				if (reading.exchange(true, std::memory_order_acquire))
					return;
				const bool posted = RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "capture memory figures", [this, a_adapter] {
					namespace Memory = basic_telemetry::process_memory;
					read.Post(std::make_unique<SlowFigures>(SlowFigures{ Memory::ReadGpu(a_adapter.low, a_adapter.high), Memory::ReadProcess(),
						Memory::ReadGpuClocks(a_adapter.low, a_adapter.high) }));
					reading.store(false, std::memory_order_release);
				});
				if (!posted)
					reading.store(false, std::memory_order_release);
			}

			std::atomic<bool> reading{ false };
			org::async::LatestSlot<SlowFigures> read;
		};

		/** @brief What the columns carry from one Present to the next. */
		struct Carried
		{
			Capture::Keys keys;
			std::int64_t lastQpc = 0;
			double lastWaitMs = 0.0;
			std::array<double, 3> lastCpuMs{};
			std::uint32_t presents = 0;
			Luid adapter;
			SlowFigures slow;
		};
		Carried g_carried;
		SlowReader g_slow;  // the executor is never destroyed, and this lives as long

		constexpr std::array kThreads{ FrameTiming::Thread::Main, FrameTiming::Thread::Render, FrameTiming::Thread::Submit };

		void RegisterColumns()
		{
			using Capture::Row;
			Capture::RegisterFrameColumns({ 0, { "frame", "present_ms" }, [](Row& a_row) {
											   auto& c = g_carried;
											   a_row.Whole(c.keys.frame);
											   a_row.Real(Util::TicksToMs(c.keys.qpc - std::exchange(c.lastQpc, c.keys.qpc)), 3);
										   } });
			Capture::RegisterFrameColumns({ 40, { "vram_mb", "budget_mb", "non_local_mb", "private_mb", "working_set_mb" }, [](Row& a_row) {
											   const auto& slow = g_carried.slow;
											   for (const auto bytes : { slow.gpu.localUsage, slow.gpu.localBudget, slow.gpu.nonLocalUsage, slow.process.privateBytes, slow.process.workingSet })
												   a_row.Whole(static_cast<std::uint64_t>(bytes) >> 20);
										   } });
			// Of present_ms, the render thread's wait for the GPU or the display. Then the threads' CPU times.
			Capture::RegisterFrameColumns({ 50, { "render_wait_ms", "main_thread_cpu_ms", "render_thread_cpu_ms", "submit_thread_cpu_ms" }, [](Row& a_row) {
											   auto& c = g_carried;
											   const double wait = FrameTiming::TotalWaitMs();
											   a_row.Real(wait - std::exchange(c.lastWaitMs, wait), 3);
											   for (std::size_t i = 0; i < kThreads.size(); ++i) {
												   const double cpu = FrameTiming::ThreadCpuMs(kThreads[i]);
												   a_row.Real(std::max(0.0, cpu - std::exchange(c.lastCpuMs[i], cpu)), 3);
											   }
										   } });
			// Empty where the driver does not report them.
			Capture::RegisterFrameColumns({ 60, { "gpu_clock_mhz", "gpu_memory_clock_mhz", "gpu_power_percent", "gpu_temperature_c" }, [](Row& a_row) {
											   const auto& clocks = g_carried.slow.clocks;
											   for (const auto value : { clocks.engineMHz, clocks.memoryMHz })
												   value ? a_row.Whole(value) : a_row.Empty();
											   for (const auto value : { clocks.powerPercent, clocks.temperatureC })
												   value > 0.0f ? a_row.Real(value, 1) : a_row.Empty();
										   } });
			Capture::RegisterFrameColumns({ 70, { "render_frame" }, [](Row& a_row) { a_row.Whole(g_carried.keys.renderFrame); } });
		}

		using Segment = RenderGraphRuntime::Segment;
		using PassKind = GpuTimingSource::CapturedPass::Kind;

		const char* KindName(PassKind a_kind)
		{
			constexpr std::array kNames{ "pass", "sub", "barrier", "other-queue" };
			static_assert(kNames.size() == static_cast<std::size_t>(PassKind::OtherQueue) + 1);
			return kNames[static_cast<std::size_t>(a_kind)];
		}

		/** @brief A row for each timed range. Those under a microsecond, passes with nothing to do, are left out. */
		std::string GpuPassesCsv(const GpuTimes& a_times)
		{
			std::string out = "render_frame,segment,epoch,kind,pass,inclusive_ms,exclusive_ms,begin_ms\n";
			auto inserter = std::back_inserter(out);
			// An epoch's ordinal among its frame's epochs of the same segment (shadow views run several a frame).
			std::map<std::pair<std::uint64_t, Segment>, std::uint32_t> ordinals;
			for (const auto& epoch : a_times.epochs) {
				const auto ordinal = ordinals[{ epoch.renderFrame, epoch.segment }]++;
				const auto segment = Util::CsvField(RenderGraphRuntime::SegmentName(epoch.segment));
				fmt::format_to(inserter, "{},{},{},span,,{:.4f},{:.4f},\n", epoch.renderFrame, segment, ordinal, epoch.spanMs, epoch.spanMs);
				for (const auto& pass : epoch.passes)
					if (pass.inclusiveMs >= 0.001)
						fmt::format_to(inserter, "{},{},{},{},{},{:.4f},{:.4f},{:.4f}\n", epoch.renderFrame, segment, ordinal, KindName(pass.kind),
							Util::CsvField(pass.name), pass.inclusiveMs, pass.kind == PassKind::Pass ? pass.exclusiveMs : pass.inclusiveMs, pass.beginMs);
			}
			return out;
		}

		class Frames final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				table.Begin(kMaxFrames);
				auto& c = g_carried;
				c = {};
				c.lastQpc = a_context.Start().qpc;
				c.lastWaitMs = FrameTiming::TotalWaitMs();
				for (std::size_t i = 0; i < kThreads.size(); ++i)
					c.lastCpuMs[i] = FrameTiming::ThreadCpuMs(kThreads[i]);
				c.adapter = GameAdapter();
				(void)g_slow.read.Take();  // from before now
			}
			void Sample(Capture::Context& a_context) override
			{
				auto& c = g_carried;
				c.keys = a_context.Now();
				g_slow.read.TakeInto(c.slow);
				if (c.presents++ % kSlowEvery == 0)
					g_slow.Ask(c.adapter);
				table.Sample();
			}
			void Write(Capture::Writer& a_writer) override
			{
				a_writer.Manifest("frames", table.Rows());
				a_writer.Manifest("framesDropped", table.Dropped());
				for (const auto& [column, rows] : table.Failed())
					a_writer.Note("frames.csv/" + column, fmt::format("failed in {} frames: its columns are empty there", rows));
				a_writer.Manifest("gpuEpochs", g_times.epochs.size());
				a_writer.Manifest("gpuEpochsDropped", g_times.epochsDropped);
				a_writer.Text("frames.csv", table.Csv());
				if (g_times.timed)
					a_writer.Text("gpu-passes.csv", GpuPassesCsv(g_times));
				else
					a_writer.Note("gpu-passes.csv", "skipped: no GPU timings in this capture");
				g_times = {};
			}

		private:
			Capture::FrameTable table;
		};
	}

	void RegisterFrames()
	{
		RegisterColumns();
		Capture::Register({ .name = "gpu timing", .stage = Capture::Stage::Contents, .deadline = kReadyPatience, .order = Capture::kOrderGpuTiming },
			std::make_unique<GpuTiming>());
		Capture::Register({ .name = "frames.csv" }, std::make_unique<Frames>());
	}
}
