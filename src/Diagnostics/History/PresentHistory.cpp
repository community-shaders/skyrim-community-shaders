#include "Diagnostics/History/PresentHistory.h"

#include "Diagnostics/MainThreadStacks.h"
#include "Globals.h"
#include "RenderGraph/Native/PresentTrace.h"
#include "Snapshot/FrameCamera.h"
#include "State.h"
#include "Utils/Clocks.h"
#include "Utils/Format.h"
#include "Utils/Modules.h"

#include <Render/Capture/RunRing.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace Diagnostics::History::Presents
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		using ThreadStack = MainThreadStacks::ThreadStack;

		// Slow is this long, and this many times the recent presents, so a game that runs at 20 frames a second has no slow present in each.
		constexpr double kSlowMs = 30.0;
		constexpr double kSlowTimes = 3.0;
		// The first stacks come as often as the watchdog looks, 5 ms apart. A present that stays slow gets one every 50 ms.
		constexpr std::uint32_t kDenseStacks = 20, kMostStacks = 60;
		constexpr std::int64_t kSparseNs = 50'000'000;

		constexpr std::uint32_t kUnknown = UINT32_MAX;

		struct Present
		{
			std::uint64_t number = 0;
			std::int64_t ended = 0;
			Queued queued;
			float intervalMs = 0.0f, queuedMs = 0.0f, waitsMs = 0.0f, acquireMs = 0.0f, callMs = 0.0f, wholeMs = 0.0f;
			float gpuWaitMs = 0.0f, limiterMs = 0.0f, reflexMs = 0.0f;
			std::uint32_t framesShown = kUnknown, status = kUnknown;
		};
		struct Stack
		{
			std::uint64_t present = 0;
			std::uint64_t afterNs = 0;  // since the present began
			std::uint64_t count = 0;
			std::array<std::uintptr_t, 45> frames{};  // count of them, innermost first
		};

		struct Rings
		{
			org::capture::LastValues<Present, 8192> presents;
			org::capture::LastValues<Present, 64> slow;
			org::capture::LastValues<Stack, 1024> stacks;
		};
		// Never destroyed: the presenting thread runs until the process ends.
		Rings& Get()
		{
			static auto* const rings = new Rings();
			return *rings;
		}

		HANDLE Timer()
		{
			static const HANDLE timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
			return timer;
		}

		// The present under way, from the presenting thread to the watchdog's.
		std::atomic<std::uint64_t> g_number{ 0 };  // zero between two presents
		std::atomic<std::int64_t> g_began{ 0 };
		std::atomic<std::int64_t> g_slowFromNs{ 0 };
		std::atomic<const ThreadStack*> g_thread{ nullptr };

		/** @brief The presenting thread's own. */
		struct Presenter
		{
			std::uint64_t presents = 0;
			std::int64_t lastEnded = 0;
			double usualMs = 0.0;
			std::int64_t began = 0;
			double slowMs = kSlowMs;
			std::optional<Present> now;    // what Shown noted of the present under way
			std::optional<Present> ended;  // the last one, until the next begins: DLSS-G's word on it comes after it
			bool endedSlow = false;
			std::uint32_t thread = 0;
		};
		Presenter g_presenter;

		double Ms(std::int64_t a_ns) { return static_cast<double>(a_ns) * 1e-6; }

		void Keep()
		{
			auto& p = g_presenter;
			if (!p.ended)
				return;
			Get().presents.Push(*p.ended);
			if (p.endedSlow)
				Get().slow.Push(*p.ended);
			p.ended.reset();
		}

		/** @brief The angle between two rotations, in degrees. Exact for small ones, where the trace's arc cosine is not. */
		float AngleBetween(const RE::NiMatrix3& a_from, const RE::NiMatrix3& a_to)
		{
			double sum = 0.0;
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c) {
					const double d = static_cast<double>(a_to.entry[r][c]) - a_from.entry[r][c];
					sum += d * d;
				}
			return static_cast<float>(2.0 * std::asin((std::min)(1.0, std::sqrt(sum / 8.0))) * 57.29577951308232);
		}

		std::string Number(std::uint32_t a_value) { return a_value == kUnknown ? std::string() : std::to_string(a_value); }

		/** @brief With frame generation off, the ids and the inputs mean nothing. */
		bool Generates(const Present& a_present) { return a_present.queued.frameGen.method != FrameGen::Method::kNone; }

		std::string Skipped(const Present& a_present)
		{
			const auto* const why = a_present.queued.frameGen.skipped;
			return Generates(a_present) && why ? why : "";
		}
	}

	Queued Queue(const FrameGenInputs& a_frameGen)
	{
		static std::optional<std::pair<RE::NiMatrix3, RE::NiPoint3>> s_last;
		Queued queued{ .at = Util::ClockNs(), .frame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0, .frameGen = a_frameGen };
		if (const auto& view = Snapshot::FrameCamera::View(); view.valid) {
			if (s_last) {
				queued.cameraTurn = AngleBetween(s_last->first, view.rotation);
				queued.cameraMove = s_last->second.GetDistance(view.position);
			}
			s_last = { view.rotation, view.position };
		}
		return queued;
	}

	Presenting::Presenting()
	{
		auto& p = g_presenter;
		Keep();
		if (const auto thread = GetCurrentThreadId(); std::exchange(p.thread, thread) != thread)
			g_thread.store(new ThreadStack(ThreadStack::Mine()), std::memory_order_release);  // kept: the watchdog may hold the last one
		p.now.reset();
		p.slowMs = (std::max)(kSlowMs, kSlowTimes * p.usualMs);
		p.began = Util::ClockNs();
		g_began.store(p.began, std::memory_order_relaxed);
		g_slowFromNs.store(static_cast<std::int64_t>(p.slowMs * 1e6), std::memory_order_relaxed);
		g_number.store(++p.presents, std::memory_order_release);
		LARGE_INTEGER due{ .QuadPart = -static_cast<LONGLONG>(p.slowMs * 1e4) };  // 100 ns steps from now
		SetWaitableTimer(Timer(), &due, 0, nullptr, nullptr, FALSE);
	}

	Presenting::~Presenting()
	{
		g_number.store(0, std::memory_order_release);
		CancelWaitableTimer(Timer());
		auto& p = g_presenter;
		const auto now = Util::ClockNs();
		const double wholeMs = Ms(now - p.began);
		p.usualMs += ((std::min)(wholeMs, p.slowMs) - p.usualMs) / 32.0;
		if (!p.now)
			return;
		auto& present = *p.now;
		present.number = p.presents;
		present.ended = now;
		present.wholeMs = static_cast<float>(wholeMs);
		present.queuedMs = static_cast<float>(Ms(p.began - present.queued.at));
		present.intervalMs = p.lastEnded ? static_cast<float>(Ms(now - p.lastEnded)) : 0.0f;
		p.lastEnded = now;
		p.endedSlow = wholeMs >= p.slowMs;
		p.ended = std::exchange(p.now, std::nullopt);
	}

	void Presenting::Shown(const Queued& a_queued, const RenderGraph::Engine::Native::PresentTrace::Frame& a_frame, Clock::time_point a_waited, double a_acquireMs, double a_callMs)
	{
		auto& p = g_presenter;
		p.now = Present{ .queued = a_queued,
			.waitsMs = static_cast<float>(Ms(std::chrono::duration_cast<std::chrono::nanoseconds>(a_waited.time_since_epoch()).count() - p.began)),
			.acquireMs = static_cast<float>(a_acquireMs),
			.callMs = static_cast<float>(a_callMs),
			.gpuWaitMs = a_frame.gpuWaitMs,
			.limiterMs = a_frame.limiterSleepMs + a_frame.movedSleepMs,
			.reflexMs = a_frame.reflexSleepMs };
	}

	void NoteGenerated(std::uint32_t a_framesShown, std::uint32_t a_status)
	{
		if (auto& ended = g_presenter.ended) {
			ended->framesShown = a_framesShown;
			ended->status = a_status;
		}
	}

	void* SlowEvent() { return Timer(); }

	bool SampleSlow()
	{
		static std::uint64_t s_number = 0;
		static std::uint32_t s_stacks = 0;
		static std::int64_t s_last = 0;
		const auto number = g_number.load(std::memory_order_acquire);
		const auto* const thread = g_thread.load(std::memory_order_acquire);
		const auto now = Util::ClockNs();
		const auto began = g_began.load(std::memory_order_relaxed);
		// The timer may be a little early, and a present may begin between the reads. The next look then sees it.
		if (!number || !thread || now - began < g_slowFromNs.load(std::memory_order_relaxed) - 1'000'000 || IsDebuggerPresent())
			return false;
		if (std::exchange(s_number, number) != number)
			s_stacks = 0;
		if (s_stacks >= kMostStacks)
			return false;
		if (s_stacks >= kDenseStacks && now - s_last < kSparseNs)
			return true;
		std::string error;
		const auto frames = thread->Sample(error);
		// It ended meanwhile, so the stack may be of what came after it.
		if (g_number.load(std::memory_order_acquire) != number)
			return false;
		++s_stacks;
		s_last = now;
		if (frames.empty())
			return true;
		Stack stack{ .present = number, .afterNs = static_cast<std::uint64_t>(now - began) };
		stack.count = (std::min)(frames.size(), stack.frames.size());
		std::copy_n(frames.begin(), stack.count, stack.frames.begin());
		Get().stacks.Push(stack);
		return true;
	}

	std::string Csv(std::int64_t a_startNs)
	{
		std::uint64_t lost = 0;
		std::string out =
			"seconds,present,render_frame,interval_ms,queued_ms,waits_ms,image_ms,call_ms,whole_ms,gpu_wait_ms,limiter_ms,reflex_sleep_ms,camera_turn_deg,camera_move,"
			"frame_generation,frames_shown,dlssg_status,marker_id,constants_id,inputs_id,no_inputs_because\n";
		auto to = std::back_inserter(out);
		for (const auto& p : Get().presents.Read(lost)) {
			fmt::format_to(to, "{:.4f},{},{},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.2f},{},{},{},", Ms(p.ended - a_startNs) * 1e-3, p.number,
				p.queued.frame, p.intervalMs, p.queuedMs, p.waitsMs, p.acquireMs, p.callMs, p.wholeMs, p.gpuWaitMs, p.limiterMs, p.reflexMs, p.queued.cameraTurn,
				p.queued.cameraMove, FrameGen::Name(p.queued.frameGen.method), Number(p.framesShown), Number(p.status));
			if (Generates(p))
				fmt::format_to(to, "{},{},{},{}\n", p.queued.frameGen.marker, Number(p.queued.frameGen.constants), Number(p.queued.frameGen.inputs), Util::CsvField(Skipped(p)));
			else
				out += ",,,\n";
		}
		return out;
	}

	std::string Slow(std::int64_t a_startNs)
	{
		std::uint64_t lost = 0, lostStacks = 0;
		const auto slow = Get().slow.Read(lost);
		const auto stacks = Get().stacks.Read(lostStacks);
		std::string out = fmt::format(
			"The last slow presents since the game started: {} ms or more, and {} times the recent ones. {} in all, the newest last.\n"
			"Seconds are from the start of the capture, so those before it are below 0. Each stack is of the thread that presents, innermost first.\n",
			kSlowMs, kSlowTimes, lost + slow.size());
		auto to = std::back_inserter(out);
		for (const auto& p : slow) {
			fmt::format_to(to,
				"\n== {:.3f} s, present {}, render frame {}: {:.1f} ms. Waits for other work {:.1f}, for an image {:.1f}, the swap chain's Present {:.1f} ms.\n"
				"   The camera had turned {:.2f} degrees. Frame generation: {}",
				Ms(p.ended - a_startNs) * 1e-3, p.number, p.queued.frame, p.wholeMs, p.waitsMs, p.acquireMs, p.callMs, p.queued.cameraTurn,
				FrameGen::Name(p.queued.frameGen.method));
			if (p.framesShown != kUnknown)
				fmt::format_to(to, ", {} frames shown, status {:#x}", p.framesShown, p.status);
			if (const auto why = Skipped(p); !why.empty())
				fmt::format_to(to, ", no inputs: {}", why);
			out += '\n';
			bool any = false;
			for (auto at = std::ranges::find(stacks, p.number, &Stack::present); at != stacks.end() && at->present == p.number;) {
				const auto frames = std::span(at->frames).first(at->count);
				const auto next = std::find_if(at, stacks.end(), [&](const Stack& a_stack) {
					return a_stack.present != p.number || !std::ranges::equal(std::span(a_stack.frames).first(a_stack.count), frames);
				});
				fmt::format_to(to, "   {:.0f} to {:.0f} ms ({} stacks):\n", Ms(static_cast<std::int64_t>(at->afterNs)), Ms(static_cast<std::int64_t>(std::prev(next)->afterNs)), next - at);
				for (const auto frame : frames)
					fmt::format_to(to, "      {}\n", Util::ModuleOffset(frame));
				at = next;
				any = true;
			}
			if (!any)
				out += "   no stack was read\n";
		}
		return out;
	}
}
