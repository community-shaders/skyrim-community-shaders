// frames.csv, a row for each Present of the window, and the GPU's times: gpu-passes.csv and gpu-summary.txt. The render graph times every
// pass of every epoch. Without a graph, D3D11 timestamps time the frame and its sections.

#include "SectionsInternal.h"

#include "GpuFrameTimer.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/FrameTiming.h"
#include "Vram/VramLedger.h"

#include <BasicTelemetry/ProcessMemory.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <map>
#include <unordered_map>

namespace Diagnostics::Sections
{
	namespace
	{
		constexpr std::size_t kMaxFrames = 8192;
		constexpr std::size_t kMaxEpochs = std::size_t(1) << 17;
		// The kernel's and the driver's figures cost calls into them: every so many Presents, carried between.
		constexpr std::uint32_t kSlowEvery = 10;
		// How long the window waits for the GPU's first timed frame. Past it the window starts without, and the manifest says so.
		constexpr auto kReadyPatience = std::chrono::seconds(10);
		// How long the zip waits for the window's last frames.
		constexpr auto kLastPatience = std::chrono::seconds(3);

		/** @brief The GPU's times. The timing section fills them, and the worker writes them with frames.csv. */
		struct GpuTimes
		{
			bool graph = false, d3d11 = false;                      // which of the two timed the window
			std::vector<RenderGraphRuntime::CapturedEpoch> epochs;  // nothing past kMaxEpochs
			std::uint64_t epochsDropped = 0;
			std::vector<GpuFrameTimer::Frame> d3d11Frames;
			std::uint64_t d3d11Missed = 0;  // frames not timed, those before the window too
		};
		GpuTimes g_times;

		/**
		 * @brief Times the GPU from before the window to its last frame. The switch makes the graph record its kept passes again, so the
		 * window waits for the first epoch that was timed after it.
		 */
		class GpuTiming final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				g_times = {};
				lastFrame = 0;
				lastDeadline.reset();
				if (RenderGraphRuntime::Get().IsActive()) {
					RenderGraphRuntime::Get().BeginCaptureTiming();
					g_times.graph = graphOn = true;
				} else if (const auto refused = GpuFrameTimer::Start(); refused.empty())
					g_times.d3d11 = true;
				else
					a_context.Note("gpu timing", "skipped: " + refused);
			}

			bool Poll(Capture::Context& a_context) override
			{
				if (!On())
					return true;
				if (a_context.Ended())
					return Finish(a_context);
				// Frames from before the window are not the capture's.
				bool ready = false;
				if (g_times.d3d11)
					ready = !GpuFrameTimer::Take().empty();
				else {
					auto& runtime = RenderGraphRuntime::Get();
					(void)runtime.TakeCapturedEpochs();
					// The main opaque epoch when the scene renderer draws: its kept recording is the one the switch must have rebuilt.
					ready = TheScene().draws && TheScene().draws() ? runtime.CaptureTimingReady(RenderGraphRuntime::Segment::MainOpaque) : runtime.CaptureTimingReady();
				}
				if (ready)
					a_context.Note("gpu timing", g_times.d3d11 ? "ok: D3D11 timestamps" : "ok");
				else if (a_context.LastPoll())
					a_context.Note("gpu timing", fmt::format("failed: the GPU finished no {} within {} s of the request; the window started without one",
													 g_times.d3d11 ? "timed frame" : "epoch timed per pass", kReadyPatience.count()));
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
			bool Armed() const override { return graphOn || GpuFrameTimer::Running(); }

		private:
			bool On() const { return graphOn || GpuFrameTimer::Running(); }

			void TurnOff()
			{
				if (std::exchange(graphOn, false))
					RenderGraphRuntime::Get().EndCaptureTiming();
				if (GpuFrameTimer::Running())
					GpuFrameTimer::Stop();
			}

			/** @brief Takes what the GPU finished since the last call, of the window's frames. */
			void Take(Capture::Context& a_context)
			{
				const auto inWindow = [&](std::uint64_t a_frame) {
					lastFrame = std::max(lastFrame, a_frame);
					return a_frame >= a_context.Start().renderFrame && (!a_context.Ended() || a_frame <= a_context.End().renderFrame);
				};
				if (graphOn)
					for (auto& epoch : RenderGraphRuntime::Get().TakeCapturedEpochs()) {
						if (!inWindow(epoch.renderFrame))
							continue;
						if (g_times.epochs.size() < kMaxEpochs)
							g_times.epochs.push_back(std::move(epoch));
						else
							++g_times.epochsDropped;
					}
				else if (GpuFrameTimer::Running())
					for (auto& frame : GpuFrameTimer::Take())
						if (inWindow(frame.renderFrame) && g_times.d3d11Frames.size() < kMaxFrames)
							g_times.d3d11Frames.push_back(std::move(frame));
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
				if (g_times.d3d11)
					g_times.d3d11Missed = GpuFrameTimer::Missed();
				TurnOff();
				return true;
			}

			bool graphOn = false;
			std::uint64_t lastFrame = 0;  // the latest one the GPU's times came for
			std::optional<std::chrono::steady_clock::time_point> lastDeadline;
		};

		/** @brief The figures that come from the driver and the kernel. */
		struct SlowFigures
		{
			std::uint64_t vram = 0;  // device-local usage as the driver reports it
			basic_telemetry::process_memory::Gpu gpu;
			basic_telemetry::process_memory::Process process;
			basic_telemetry::process_memory::GpuClocks clocks;
		};

		/** @brief Reads SlowFigures on a worker, one read at a time: the driver can take a millisecond to answer. */
		class SlowReader
		{
		public:
			/** @brief Render thread. */
			void Ask(Luid a_adapter)
			{
				auto idle = State::Idle;
				if (!state.compare_exchange_strong(idle, State::Reading, std::memory_order_acquire))
					return;
				const bool posted = RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "capture memory figures", [this, a_adapter] {
					namespace Memory = basic_telemetry::process_memory;
					figures = { Vram::DeviceLocalUsage(), Memory::ReadGpu(a_adapter.low, a_adapter.high), Memory::ReadProcess(),
						Memory::ReadGpuClocks(a_adapter.low, a_adapter.high) };
					state.store(State::Ready, std::memory_order_release);
				});
				if (!posted)
					state.store(State::Idle, std::memory_order_release);
			}
			/** @brief Takes a finished read. Render thread. */
			void Take(SlowFigures& a_figures)
			{
				if (state.load(std::memory_order_acquire) != State::Ready)
					return;
				a_figures = figures;
				state.store(State::Idle, std::memory_order_release);
			}

		private:
			enum class State : std::uint8_t
			{
				Idle,     // the render thread's
				Reading,  // the worker's
				Ready     // the render thread's, a finished read
			};
			std::atomic<State> state{ State::Idle };
			SlowFigures figures;
		};

		/** @brief What the columns carry from one Present to the next. Render thread. */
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
											   static const double msPerTick = [] {
												   LARGE_INTEGER frequency{};
												   QueryPerformanceFrequency(&frequency);
												   return 1000.0 / static_cast<double>(frequency.QuadPart);
											   }();
											   auto& c = g_carried;
											   a_row.Whole(c.keys.frame);
											   a_row.Real(static_cast<double>(c.keys.qpc - std::exchange(c.lastQpc, c.keys.qpc)) * msPerTick, 3);
										   } });
			Capture::RegisterFrameColumns({ 20, { "queued_coordinator", "queued_preparation", "queued_scene", "queued_streaming" }, [](Row& a_row) {
											   const auto stats = RenderGraph::Frame::SharedExecutor().GetStatistics();
											   for (std::size_t domain = 0; domain < 4; ++domain)
												   a_row.Whole(stats.queued[domain]);
										   } });
			Capture::RegisterFrameColumns({ 40, { "vram_mb", "budget_mb", "non_local_mb", "private_mb", "working_set_mb" }, [](Row& a_row) {
											   const auto& slow = g_carried.slow;
											   for (const auto bytes : { slow.vram, slow.gpu.localBudget, slow.gpu.nonLocalUsage, slow.process.privateBytes, slow.process.workingSet })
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
			// The GPU epochs submitted under it are this row's.
			Capture::RegisterFrameColumns({ 70, { "render_frame" }, [](Row& a_row) { a_row.Whole(g_carried.keys.renderFrame); } });
		}

		using Segment = RenderGraphRuntime::Segment;
		using PassKind = RenderGraphRuntime::CapturedPass::Kind;

		// The scene renderer's epochs, with the names frames.csv's columns use.
		constexpr std::pair<Segment, const char*> kSegments[] = { { Segment::ZPrepass, "z_prepass" },
			{ Segment::MainOpaque, "main_opaque" }, { Segment::ShadowView, "shadow_view" }, { Segment::SkyOcclusion, "sky_occlusion" },
			{ Segment::Reflection, "reflection" }, { Segment::Forward, "forward" }, { Segment::FirstPersonDepth, "first_person_depth" },
			{ Segment::FirstPerson, "first_person" }, { Segment::WaterMask, "water_mask" }, { Segment::WaterSurface, "water_surface" },
			{ Segment::TerrainBake, "terrain_bake" } };
		constexpr std::size_t kSegmentCount = std::size(kSegments);
		// frames.csv's main opaque pass and sub-range columns: the largest by time over the window.
		constexpr std::size_t kTopPasses = 8;
		constexpr std::size_t kTopSubRanges = 8;

		const char* KindName(PassKind a_kind)
		{
			switch (a_kind) {
			case PassKind::Pass:
				return "pass";
			case PassKind::Sub:
				return "sub";
			case PassKind::Barrier:
				return "barrier";
			default:
				return "other-queue";
			}
		}

		/** @brief a_name as a CSV column name: lower case, letters and digits, the rest '_'. */
		std::string ColumnName(std::string_view a_name)
		{
			std::string out;
			for (const char c : a_name)
				out.push_back(std::isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '_');
			return out;
		}

		std::string CsvText(std::string a_text)
		{
			std::ranges::replace(a_text, ',', ';');
			return a_text;
		}

		/** @brief Each render frame's GPU times, joined to frames.csv's rows by render frame. */
		struct FrameGpu
		{
			std::array<double, kSegmentCount> spans{};
			double allSpans = 0.0;        // every epoch's span, the CS stages' too
			double mainOpaqueBusy = 0.0;  // the main opaque passes' exclusive times
			std::array<double, kTopPasses> topPasses{};
			std::array<double, kTopSubRanges> subRanges{};
		};

		struct GpuTables
		{
			std::vector<std::string> topPasses, subRanges;
			std::unordered_map<std::uint64_t, FrameGpu> byFrame;
		};

		/** @brief The names that take a_count columns: the largest a_totals, largest first. */
		std::vector<std::string> Largest(const std::unordered_map<std::string, double>& a_totals, std::size_t a_count)
		{
			std::vector<std::pair<std::string, double>> sorted(a_totals.begin(), a_totals.end());
			std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second > b.second; });
			std::vector<std::string> names;
			for (std::size_t i = 0; i < sorted.size() && i < a_count; ++i)
				names.push_back(sorted[i].first);
			return names;
		}

		/** @brief The D3D11 sections' names, the largest by time over the window first. */
		std::vector<std::string> D3D11Sections(const GpuTimes& a_times)
		{
			std::unordered_map<std::string, double> totals;
			for (const auto& frame : a_times.d3d11Frames)
				for (const auto& section : frame.sections)
					totals[section.name] += section.ms;
			return Largest(totals, totals.size());
		}

		GpuTables BuildGpuTables(const GpuTimes& a_times)
		{
			GpuTables tables;
			std::unordered_map<std::string, double> passTotals, subTotals;
			for (const auto& epoch : a_times.epochs)
				if (epoch.segment == Segment::MainOpaque)
					for (const auto& pass : epoch.passes) {
						if (pass.kind == PassKind::Pass)
							passTotals[pass.name] += pass.exclusiveMs;
						else if (pass.kind == PassKind::Sub)
							subTotals[pass.name] += pass.inclusiveMs;
					}
			tables.topPasses = Largest(passTotals, kTopPasses);
			tables.subRanges = Largest(subTotals, kTopSubRanges);
			for (const auto& epoch : a_times.epochs) {
				auto& frame = tables.byFrame[epoch.renderFrame];
				frame.allSpans += epoch.spanMs;
				for (std::size_t i = 0; i < kSegmentCount; ++i)
					if (kSegments[i].first == epoch.segment)
						frame.spans[i] += epoch.spanMs;
				if (epoch.segment != Segment::MainOpaque)
					continue;
				for (const auto& pass : epoch.passes) {
					if (pass.kind == PassKind::Pass) {
						frame.mainOpaqueBusy += pass.exclusiveMs;
						for (std::size_t i = 0; i < tables.topPasses.size(); ++i)
							if (tables.topPasses[i] == pass.name)
								frame.topPasses[i] += pass.exclusiveMs;
					} else if (pass.kind == PassKind::Sub) {
						for (std::size_t i = 0; i < tables.subRanges.size(); ++i)
							if (tables.subRanges[i] == pass.name)
								frame.subRanges[i] += pass.inclusiveMs;
					}
				}
			}
			return tables;
		}

		/**
		 * @brief The table with the GPU's columns. They are the epochs submitted under the row's render frame, empty where none was timed
		 * (plain D3D11, or before the GPU caught up). Plain D3D11's frame and section times are the last columns, only in its captures.
		 */
		std::string FramesCsv(const Capture::FrameTable& a_table, const GpuTimes& a_times)
		{
			const auto gpu = BuildGpuTables(a_times);
			std::string names = ",gpu_all_epochs_ms";
			for (const auto& [segment, name] : kSegments)
				names += fmt::format(",gpu_{}_ms", name);
			names += ",gpu_main_opaque_busy_ms";
			for (const auto& name : gpu.topPasses)
				names += ",gpu_mo_" + ColumnName(name) + "_ms";
			for (const auto& name : gpu.subRanges)
				names += ",gpu_mo_sub_" + ColumnName(name) + "_ms";
			const auto sections = D3D11Sections(a_times);
			std::unordered_map<std::uint64_t, const GpuFrameTimer::Frame*> d3d11Frames;
			if (a_times.d3d11) {
				names += ",gpu_d3d11_frame_ms";
				for (const auto& name : sections)
					names += ",gpu_d3d11_" + ColumnName(name) + "_ms";
				for (const auto& frame : a_times.d3d11Frames)
					d3d11Frames[frame.renderFrame] = &frame;
			}
			const auto renderFrame = a_table.Column("render_frame").value();
			return a_table.Csv(names, [&](std::string& a_out, std::size_t a_row) {
				auto inserter = std::back_inserter(a_out);
				const auto frame = static_cast<std::uint64_t>(a_table.Value(a_row, renderFrame));
				if (const auto found = gpu.byFrame.find(frame); found == gpu.byFrame.end())
					a_out.append(2 + kSegmentCount + gpu.topPasses.size() + gpu.subRanges.size(), ',');
				else {
					const auto& g = found->second;
					fmt::format_to(inserter, ",{:.4f}", g.allSpans);
					for (const double span : g.spans)
						fmt::format_to(inserter, ",{:.4f}", span);
					fmt::format_to(inserter, ",{:.4f}", g.mainOpaqueBusy);
					for (std::size_t i = 0; i < gpu.topPasses.size(); ++i)
						fmt::format_to(inserter, ",{:.4f}", g.topPasses[i]);
					for (std::size_t i = 0; i < gpu.subRanges.size(); ++i)
						fmt::format_to(inserter, ",{:.4f}", g.subRanges[i]);
				}
				if (!a_times.d3d11)
					return;
				const auto found = d3d11Frames.find(frame);
				if (found == d3d11Frames.end()) {
					a_out.append(1 + sections.size(), ',');
					return;
				}
				fmt::format_to(inserter, ",{:.4f}", found->second->ms);
				for (const auto& name : sections) {
					double ms = 0.0;
					for (const auto& section : found->second->sections)
						if (name == section.name)
							ms = section.ms;
					fmt::format_to(inserter, ",{:.4f}", ms);
				}
			});
		}

		/** @brief Every timed range of every epoch in the window, one row each. Ranges under a microsecond (passes with nothing to do) are left out. */
		std::string GpuPassesCsv(const GpuTimes& a_times)
		{
			std::string out = "render_frame,segment,epoch,kind,pass,inclusive_ms,exclusive_ms,begin_ms\n";
			auto inserter = std::back_inserter(out);
			// An epoch's ordinal among its frame's epochs of the same segment (shadow views run several a frame).
			std::map<std::pair<std::uint64_t, Segment>, std::uint32_t> ordinals;
			for (const auto& epoch : a_times.epochs) {
				const auto ordinal = ordinals[{ epoch.renderFrame, epoch.segment }]++;
				const auto segment = CsvText(RenderGraphRuntime::SegmentName(epoch.segment));
				fmt::format_to(inserter, "{},{},{},span,,{:.4f},{:.4f},\n", epoch.renderFrame, segment, ordinal, epoch.spanMs, epoch.spanMs);
				for (const auto& pass : epoch.passes)
					if (pass.inclusiveMs >= 0.001)
						fmt::format_to(inserter, "{},{},{},{},{},{:.4f},{:.4f},{:.4f}\n", epoch.renderFrame, segment, ordinal, KindName(pass.kind),
							CsvText(pass.name), pass.inclusiveMs, pass.kind == PassKind::Pass ? pass.exclusiveMs : pass.inclusiveMs, pass.beginMs);
			}
			return out;
		}

		/** @brief gpu-passes.csv from D3D11 timestamps: each frame's span, its sections' spans, and the CS passes in them. */
		std::string D3D11PassesCsv(const GpuTimes& a_times)
		{
			std::string out = "render_frame,segment,epoch,kind,pass,inclusive_ms,exclusive_ms\n";
			auto inserter = std::back_inserter(out);
			for (const auto& frame : a_times.d3d11Frames) {
				fmt::format_to(inserter, "{},Frame,0,span,,{:.4f},{:.4f}\n", frame.renderFrame, frame.ms, frame.ms);
				for (const auto& section : frame.sections)
					fmt::format_to(inserter, "{},{},0,span,,{:.4f},{:.4f}\n", frame.renderFrame, CsvText(section.name), section.ms, section.ms);
				for (const auto& range : frame.ranges)
					if (range.inclusiveMs >= 0.001)
						fmt::format_to(inserter, "{},{},0,pass,{},{:.4f},{:.4f}\n", frame.renderFrame, CsvText(range.section), CsvText(range.name),
							range.inclusiveMs, range.exclusiveMs);
			}
			return out;
		}

		/** @brief The p-th percentile of a_values (sorted here). */
		double Percentile(std::vector<double>& a_values, std::size_t a_percent)
		{
			if (a_values.empty())
				return 0.0;
			std::ranges::sort(a_values);
			return a_values[(std::min)(a_values.size() - 1, a_values.size() * a_percent / 100)];
		}

		/** @brief Where the window's frame time went, the same for every graphics API: whether the render thread waited, and the GPU's clocks. */
		std::string FrameTimeSummary(const Capture::FrameTable& a_table)
		{
			const auto rows = a_table.Rows();
			if (!rows)
				return "No frame was presented in the window.\n\n";
			const auto column = [&](std::string_view a_name) {
				std::vector<double> values(rows);
				for (std::size_t row = 0; row < rows; ++row)
					values[row] = a_table.Value(row, a_table.Column(a_name).value());
				return values;
			};
			const auto sum = [&](std::string_view a_name) {
				double total = 0.0;
				for (const double value : column(a_name))
					total += value;
				return total;
			};
			auto presents = column("present_ms");
			const double present = sum("present_ms"), n = double(rows);
			std::string out = fmt::format(
				"Frame time over {} frames: mean {:.3f} ms ({:.1f} fps), p50 {:.3f}, p95 {:.3f} ms.\n"
				"The render thread waited {:.3f} ms per frame for the GPU or the display; near zero means the CPU set the frame rate.\n"
				"CPU time per frame: main thread {:.3f} ms, render thread {:.3f} ms, submission thread {:.3f} ms (zero without one; in D3D11 the main\n"
				"thread can be the render thread, and both then show the same time).\n",
				rows, present / n, present > 0.0 ? 1000.0 * n / present : 0.0, Percentile(presents, 50), Percentile(presents, 95), sum("render_wait_ms") / n,
				sum("main_thread_cpu_ms") / n, sum("render_thread_cpu_ms") / n, sum("submit_thread_cpu_ms") / n);
			const double clocked = double(std::ranges::count_if(column("gpu_clock_mhz"), [](double a_value) { return a_value > 0.0; }));
			if (clocked == 0.0)
				return out + "GPU: the driver reports no clocks.\n\n";
			const double power = sum("gpu_power_percent");
			return out + fmt::format("GPU: {:.0f} MHz, memory {:.0f} MHz, power {}, {:.0f} C.\n\n", sum("gpu_clock_mhz") / clocked, sum("gpu_memory_clock_mhz") / clocked,
							 power > 0.0 ? fmt::format("{:.1f}% of its limit", power / clocked) : std::string("not reported"), sum("gpu_temperature_c") / clocked);
		}

		/** @brief gpu-summary.txt from D3D11 timestamps: per section and CS pass, the mean over the timed frames. */
		std::string D3D11Summary(const GpuTimes& a_times, std::uint64_t a_start, std::uint64_t a_end)
		{
			const auto& frames = a_times.d3d11Frames;
			std::string out = fmt::format(
				"Capture GPU summary: render frames {} to {}, {} timed with D3D11 timestamps, {} missed since the request.\n"
				"Times are ms per timed frame. The frame runs from after one Present to before the next. Sections split it without gaps. Passes are\n"
				"Community Shaders' own work inside a section, exclusive of passes inside them; the rest of a section is the engine's.\n"
				"A GPU waiting for the CPU inside a section counts as that section's time, so compare these only where the render thread waited.\n",
				a_start, a_end, frames.size(), a_times.d3d11Missed);
			if (frames.empty())
				return out + "\nNo timed frame completed in the window.\n";
			const double perFrame = 1.0 / double(frames.size());
			std::vector<double> totals;
			double total = 0.0;
			std::unordered_map<std::string, double> sectionMs;
			std::map<std::string, std::map<std::string, std::pair<double, double>>> passes;  // by section, then name: exclusive, inclusive
			for (const auto& frame : frames) {
				totals.push_back(frame.ms);
				total += frame.ms;
				for (const auto& section : frame.sections)
					sectionMs[section.name] += section.ms;
				for (const auto& range : frame.ranges) {
					auto& pass = passes[range.section][range.name];
					pass.first += range.exclusiveMs;
					pass.second += range.inclusiveMs;
				}
			}
			out += fmt::format("\nFrame: {:.3f} ms; p50 {:.3f}, p95 {:.3f} ms\n", total * perFrame, Percentile(totals, 50), Percentile(totals, 95));
			for (const auto& name : D3D11Sections(a_times)) {
				out += fmt::format("\n{}: {:.3f} ms\n", name, sectionMs[name] * perFrame);
				std::vector<std::pair<std::string, std::pair<double, double>>> sorted(passes[name].begin(), passes[name].end());
				std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
				for (const auto& [pass, ms] : sorted)
					if (ms.first * perFrame >= 0.001)
						out += fmt::format("  pass        {:8.3f} excl {:8.3f} incl  {}\n", ms.first * perFrame, ms.second * perFrame, pass);
			}
			return out;
		}

		/** @brief The window's GPU time per epoch kind and per pass: per frame means over the window's render frames. */
		std::string GpuSummary(const GpuTimes& a_times, std::uint64_t a_start, std::uint64_t a_end)
		{
			const std::uint64_t frames = a_end >= a_start ? a_end - a_start + 1 : 1;
			std::string out = fmt::format(
				"Capture GPU summary: render frames {} to {} ({} frames), {} timed epochs{}.\n"
				"Times are ms from the render graph's timestamps. Per frame: the total over the window divided by its {} frames. A span runs from an\n"
				"epoch's first pass's begin to its last pass's end on the graphics queue; exclusive time starts at the previous pass's end, so\n"
				"overlapping passes are not counted twice. Sub-ranges are parts of a pass (inside its time); barriers are batches around passes.\n"
				"The timestamps cost GPU time themselves, most of it between passes: each command list resets and copies its own, and on cards other\n"
				"than AMD's each range waits for its work. Compare modes by frame times from outside the capture.\n",
				a_start, a_end, frames, a_times.epochs.size(),
				a_times.epochsDropped ? fmt::format(" ({} more dropped past the capture's capacity)", a_times.epochsDropped) : std::string(), frames);
			struct PassTotal
			{
				double inclusive = 0.0, exclusive = 0.0;
				std::uint64_t count = 0;
			};
			struct SegmentTotal
			{
				std::uint64_t epochs = 0;
				double span = 0.0;
				std::unordered_map<std::uint64_t, double> frameSpans;
				std::map<std::pair<PassKind, std::string>, PassTotal> passes;
			};
			std::map<Segment, SegmentTotal> segments;
			for (const auto& epoch : a_times.epochs) {
				auto& segment = segments[epoch.segment];
				++segment.epochs;
				segment.span += epoch.spanMs;
				segment.frameSpans[epoch.renderFrame] += epoch.spanMs;
				for (const auto& pass : epoch.passes) {
					auto& total = segment.passes[{ pass.kind, pass.name }];
					total.inclusive += pass.inclusiveMs;
					total.exclusive += pass.kind == PassKind::Pass ? pass.exclusiveMs : pass.inclusiveMs;
					++total.count;
				}
			}
			std::vector<std::pair<Segment, const SegmentTotal*>> order;
			for (const auto& [segment, total] : segments)
				order.emplace_back(segment, &total);
			std::ranges::sort(order, [](const auto& a, const auto& b) { return a.second->span > b.second->span; });
			const double perFrame = 1.0 / double(frames);
			for (const auto& [segment, total] : order) {
				std::vector<double> spans;
				spans.reserve(total->frameSpans.size());
				for (const auto& [frame, span] : total->frameSpans)
					spans.push_back(span);
				const double longest = spans.empty() ? 0.0 : *std::ranges::max_element(spans);
				out += fmt::format("\n{}: {:.3f} ms span per frame, {:.2f} epochs per frame; in the {} frames it ran: p50 {:.3f}, p95 {:.3f}, max {:.3f} ms\n",
					RenderGraphRuntime::SegmentName(segment), total->span * perFrame, double(total->epochs) * perFrame, spans.size(), Percentile(spans, 50),
					Percentile(spans, 95), longest);
				std::vector<std::pair<std::pair<PassKind, std::string>, PassTotal>> passes(total->passes.begin(), total->passes.end());
				std::ranges::sort(passes, [](const auto& a, const auto& b) { return a.second.exclusive > b.second.exclusive; });
				double busy = 0.0;
				for (const auto& [key, pass] : passes)
					if (key.first == PassKind::Pass)
						busy += pass.exclusive;
				out += fmt::format("  in passes (exclusive): {:.3f} ms per frame\n", busy * perFrame);
				for (const auto& [key, pass] : passes) {
					if (pass.exclusive * perFrame < 0.001)
						continue;
					out += fmt::format("  {:<11} {:8.3f} excl {:8.3f} incl  {}\n", KindName(key.first), pass.exclusive * perFrame, pass.inclusive * perFrame, key.second);
				}
			}
			if (segments.empty())
				out += "\nNo timed epoch completed in the window.\n";
			return out;
		}

		/** @brief frames.csv, and the GPU's files, which it shares its frames with. */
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
			}
			void Sample(Capture::Context& a_context) override
			{
				auto& c = g_carried;
				c.keys = a_context.Now();
				if (c.presents++ % kSlowEvery == 0)
					g_slow.Ask(c.adapter);
				g_slow.Take(c.slow);
				table.Sample();
			}
			void Write(Capture::Writer& a_writer) override
			{
				const auto start = a_writer.Start().renderFrame, end = a_writer.End().renderFrame;
				a_writer.Manifest("frames", table.Rows());
				a_writer.Manifest("framesDropped", table.Dropped());
				a_writer.Manifest("gpuEpochs", g_times.epochs.size());
				a_writer.Manifest("gpuEpochsDropped", g_times.epochsDropped);
				a_writer.Manifest("gpuD3D11Frames", g_times.d3d11Frames.size());
				a_writer.Text("frames.csv", FramesCsv(table, g_times));
				if (g_times.graph)
					a_writer.Text("gpu-passes.csv", GpuPassesCsv(g_times));
				else if (g_times.d3d11)
					a_writer.Text("gpu-passes.csv", D3D11PassesCsv(g_times));
				else
					a_writer.Note("gpu-passes.csv", "skipped: no GPU timings this session");
				a_writer.Text("gpu-summary.txt", FrameTimeSummary(table) + (g_times.graph    ? GpuSummary(g_times, start, end) :
																			   g_times.d3d11 ? D3D11Summary(g_times, start, end) :
																							   std::string("No GPU timings this session.\n")));
				g_times = {};
			}

		private:
			Capture::FrameTable table;
		};
	}

	void RegisterFrames()
	{
		RegisterColumns();
		// Last of the sections that change the frame: the window's frames are timed without their passes.
		Capture::Register({ .name = "gpu timing", .stage = Capture::Stage::Contents, .perturbs = Capture::Perturbs::Yes, .deadline = kReadyPatience, .order = 1000 },
			std::make_unique<GpuTiming>());
		Capture::Register({ .name = "frames.csv" }, std::make_unique<Frames>());
	}
}
