#include "Diagnostics/History/History.h"

#include "Diagnostics/Capture/Helpers.h"
#include "Diagnostics/History/MemoryHistory.h"
#include "Diagnostics/History/PresentHistory.h"
#include "Diagnostics/Sections/FrameRecords.h"
#include "Globals.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "State.h"
#include "Utils/Clocks.h"
#include "Utils/FrameTiming.h"

#include <Render/Capture/RunRing.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <vector>

namespace Diagnostics::History
{
	namespace
	{
		constexpr double kLongFrameMs = 50.0;

		struct Event
		{
			std::int64_t at = 0;  // steady_clock, nanoseconds, as the graph's submissions have it
			std::uint64_t frame = 0;
			std::array<char, 80> what{};
			std::array<char, 256> detail{};
		};
		struct Frame
		{
			std::int64_t at = 0;
			std::uint64_t frame = 0;
			float presentMs = 0.0f, waitMs = 0.0f;
			std::uint64_t kind = 0;  // RenderGraph::Frame::Kind
		};

		constexpr auto kKinds = static_cast<std::size_t>(Kind::Count);
		constexpr std::array<const char*, kKinds> kNames{ "build", "skipped", "size", "long-frame", "menu" };

		struct Rings
		{
			std::array<org::capture::LastValues<Event, 1024>, kKinds> events;
			org::capture::LastValues<Frame, 8192> frames;
		};
		// Never destroyed: a thread may still note something while the process ends.
		Rings& Get()
		{
			static auto* const rings = new Rings();
			return *rings;
		}

		std::uint64_t FrameNow() { return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0; }

		template <std::size_t N>
		void Copy(std::array<char, N>& a_to, std::string_view a_from)
		{
			std::ranges::transform(a_from.substr(0, N - 1), a_to.begin(), [](char c) { return c == '\t' || c == '\n' || c == '\r' ? ' ' : c; });
		}

		const char* KindOf(const Frame& a_frame) { return ::RenderGraph::Frame::KindName(static_cast<::RenderGraph::Frame::Kind>(a_frame.kind)); }

		/** @brief Seconds before the capture's window started, below 0, or after it. */
		double Since(std::int64_t a_at, const Capture::Keys& a_start)
		{
			// steady_clock and the keys' counter tick together.
			return static_cast<double>(a_at - Util::ClockNs()) * 1e-9 + Util::TicksToMs(Util::ClockTicks() - a_start.qpc) * 1e-3;
		}

		std::string Events(const Capture::Keys& a_start)
		{
			struct Row
			{
				Event event;
				std::size_t kind;
			};
			std::vector<Row> rows;
			std::string older;
			for (std::size_t kind = 0; kind < kKinds; ++kind) {
				std::uint64_t lost = 0;
				for (const auto& event : Get().events[kind].Read(lost))
					rows.push_back({ event, kind });
				if (lost)
					older += fmt::format("# {} older {} events were replaced\n", lost, kNames[kind]);
			}
			std::ranges::stable_sort(rows, {}, [](const Row& a_row) { return a_row.event.at; });
			std::string out = older + "seconds\trender_frame\tkind\twhat\tdetail\n";
			for (const auto& [event, kind] : rows)
				out += fmt::format("{:.4f}\t{}\t{}\t{}\t{}\n", Since(event.at, a_start), event.frame, kNames[kind], event.what.data(), event.detail.data());
			return out;
		}

		std::string Frames(const Capture::Keys& a_start)
		{
			std::uint64_t lost = 0;
			std::string out = "seconds,render_frame,present_ms,render_wait_ms,kind\n";
			for (const auto& frame : Get().frames.Read(lost))
				out += fmt::format("{:.4f},{},{:.3f},{:.3f},{}\n", Since(frame.at, a_start), frame.frame, frame.presentMs, frame.waitMs, KindOf(frame));
			return out;
		}

		std::string Submissions(const Capture::Keys& a_start)
		{
			std::uint64_t lost = 0;
			std::string out = "seconds,host_frame,epoch,name,lease,generation,copy,segments,batches,logs\n";
			for (const auto& run : org::capture::SubmittedRuns(lost)) {
				std::string logs;
				for (std::uint32_t batch = 0; batch < (std::min)(run.batches, org::capture::SubmittedRun::kLogs); ++batch)
					logs += (batch ? " " : "") + (run.logs[batch] ? std::to_string(run.logs[batch]) : std::string("-"));
				out += fmt::format("{:.4f},{},{},{},{},{},{},{},{},{}\n", Since(run.at, a_start), run.hostFrame, run.epoch, Sections::EpochName(run.epoch), run.run.lease,
					run.run.generation, run.run.Published() ? std::to_string(run.run.copy) : std::string{}, run.segments, run.batches, logs);
			}
			return out;
		}
	}

	void Note(Kind a_kind, std::string_view a_what, std::string_view a_detail)
	{
		Event event{ .at = Util::ClockNs(), .frame = FrameNow() };
		Copy(event.what, a_what);
		Copy(event.detail, a_detail);
		Get().events[static_cast<std::size_t>(a_kind)].Push(event);
	}

	void OnPresent()
	{
		static std::int64_t last = 0;
		static double lastWait = 0.0;
		const auto now = Util::ClockNs();
		const double wait = FrameTiming::TotalWaitMs();
		Frame frame{ .at = now, .frame = FrameNow(), .kind = static_cast<std::uint64_t>(::RenderGraph::Frame::Driver::Current().kind) };
		if (last) {
			frame.presentMs = static_cast<float>(static_cast<double>(now - last) * 1e-6);
			frame.waitMs = static_cast<float>(wait - lastWait);
		}
		last = now;
		lastWait = wait;
		Get().frames.Push(frame);
		if (frame.presentMs >= kLongFrameMs)
			Note(Kind::LongFrame, KindOf(frame), fmt::format("{:.1f} ms since the last present, {:.1f} ms of it the render thread waited", frame.presentMs, frame.waitMs));
	}

	void Register()
	{
		Capture::RegisterRing({ .name = "history/" }, [](const Capture::Keys& a_start, const Capture::Keys&) {
			const auto startNs = Util::ClockNs() - static_cast<std::int64_t>(Util::TicksToMs(Util::ClockTicks() - a_start.qpc) * 1e6);
			return Capture::Files{ { .name = "history/events.tsv", .text = Events(a_start) }, { .name = "history/frames.csv", .text = Frames(a_start) },
				{ .name = "history/submissions.csv", .text = Submissions(a_start) },
				{ .name = "history/memory.csv", .text = Memory::Csv(startNs) }, { .name = "history/presents.csv", .text = Presents::Csv(startNs) },
				{ .name = "history/slow-presents.txt", .text = Presents::Slow(startNs) } };
		});
	}
}
