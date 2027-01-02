#include "Diagnostics/MainThreadStacks.h"

#include "CrashDump.h"
#include "Diagnostics/History/PresentHistory.h"
#include "Utils/Clocks.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

namespace Diagnostics::MainThreadStacks
{
	namespace
	{
		// Written by the main thread before its first update is announced.
		ThreadStack mainThread;

		std::atomic<std::shared_ptr<Samples>> wanted;  // what a capture samples into, null for none

		/** @brief Set when a capture begins, so the watchdog's wait ends early. */
		HANDLE WakeUp()
		{
			static const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			return event;
		}

		/** @brief A copy of a thread's stack, and the return addresses in it. */
		struct StackCopy
		{
			CONTEXT context;
			ThreadStack thread;
			std::uintptr_t low;
			std::size_t size;
			std::array<std::uintptr_t, 64> frames{};
			std::size_t count = 0;
		};

		/** @brief Unwinds a StackCopy, in GuardedWalk. */
		__declspec(noinline) void WalkCopy(void* a_copy)
		{
			auto& walk = *static_cast<StackCopy*>(a_copy);
			auto& context = walk.context;
			// Stack addresses the thread saved point into its own stack, so each is moved into the copy before it is followed.
			const auto rebase = [&](DWORD64& a_register) {
				if (a_register >= walk.thread.low && a_register < walk.thread.high)
					a_register = a_register - walk.thread.low + walk.low;
			};
			while (walk.count < walk.frames.size() && context.Rip) {
				for (auto* saved : { &context.Rsp, &context.Rbp, &context.Rbx, &context.Rsi, &context.Rdi, &context.R12, &context.R13, &context.R14, &context.R15 })
					rebase(*saved);
				if (context.Rsp % 8 || context.Rsp < walk.low || context.Rsp + 8 > walk.low + walk.size)
					break;
				walk.frames[walk.count++] = context.Rip;
				CrashDump::StepOut(context);
			}
		}

		void Take(Samples& a_samples, std::uint64_t a_lastUpdate)
		{
			const auto now = Util::AwakeMs();
			if (!a_lastUpdate || now < a_lastUpdate + kSlowUpdateMs || IsDebuggerPresent())
				return;
			auto* const row = a_samples.Next();
			if (!row)
				return;
			row->at = Util::ClockTicks();
			row->sinceBeatMs = now - a_lastUpdate;
			std::string error;
			const auto frames = SampleOnce(error);
			if (frames.empty())
				return;
			row->count = (std::min)(frames.size(), row->frames.size());
			std::copy_n(frames.begin(), row->count, row->frames.begin());
			a_samples.Added();
		}
	}

	std::shared_ptr<const Samples> Begin()
	{
		auto samples = std::make_shared<Samples>();
		wanted.store(samples, std::memory_order_release);
		SetEvent(WakeUp());
		return samples;
	}

	void End() noexcept { wanted.store(nullptr, std::memory_order_release); }

	void SetMainThread()
	{
		mainThread = ThreadStack::Mine();
	}

	std::uint32_t MainThread() { return mainThread.thread; }

	std::vector<std::uintptr_t> SampleOnce(std::string& a_error) { return mainThread.Sample(a_error); }

	ThreadStack ThreadStack::Mine()
	{
		ULONG_PTR low = 0, high = 0;
		GetCurrentThreadStackLimits(&low, &high);
		return { GetCurrentThreadId(), low, high };
	}

	std::vector<std::uintptr_t> ThreadStack::Sample(std::string& a_error) const
	{
		// Only the copy happens while the thread is suspended: a walk takes loader locks, which it could hold.
		constexpr std::size_t kTail = 256 * 1024;  // zeros after the copy, for a frame that claims to reach past the stack's end
		const std::size_t size = high - low;
		const HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, thread);
		auto* const copy = static_cast<std::byte*>(VirtualAlloc(nullptr, size + kTail, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
		std::vector<std::uintptr_t> frames;
		if (handle && copy) {
			// Touched before the suspension, so the copy takes no page faults.
			std::memset(copy, 0, size + kTail);
			CONTEXT context{};
			context.ContextFlags = CONTEXT_FULL;
			bool read = false;
			// No heap, lock or log while the thread is suspended: it may hold any of them.
			if (SuspendThread(handle) != static_cast<DWORD>(-1)) {
				read = GetThreadContext(handle, &context) && context.Rsp >= low && context.Rsp < high;
				if (read)
					std::memcpy(copy + (context.Rsp - low), reinterpret_cast<const void*>(context.Rsp), high - context.Rsp);
				ResumeThread(handle);
			}
			if (!read)
				a_error = "its registers could not be read";
			if (read) {
				StackCopy walk{ .context = context, .thread = *this, .low = reinterpret_cast<std::uintptr_t>(copy), .size = size };
				// A frame without unwind data makes the walk guess, and a wrong guess can fault. The frames before it are kept.
				(void)CrashDump::GuardedWalk(&WalkCopy, &walk);
				frames.assign(walk.frames.begin(), walk.frames.begin() + walk.count);
			}
		} else {
			a_error = handle ? "no memory for the copy of its stack" : fmt::format("it could not be opened (Win32 error {})", GetLastError());
		}
		if (copy)
			VirtualFree(copy, 0, MEM_RELEASE);
		if (handle)
			CloseHandle(handle);
		return frames;
	}

	void WaitAndSample(std::uint64_t a_ms, const std::atomic<std::uint64_t>& a_lastUpdate)
	{
		const auto end = Util::AwakeMs() + a_ms;
		const std::array<HANDLE, 2> events{ WakeUp(), History::Presents::SlowEvent() };
		for (auto now = Util::AwakeMs(); now < end; now = Util::AwakeMs()) {
			const auto samples = wanted.load(std::memory_order_acquire);
			if (samples)
				Take(*samples, a_lastUpdate.load(std::memory_order_acquire));
			if (History::Presents::SampleSlow() || samples)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			else
				(void)WaitForMultipleObjects(static_cast<DWORD>(events.size()), events.data(), FALSE, static_cast<DWORD>(end - now));
		}
	}
}
