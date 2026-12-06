#include "Utils/UProfWindow.h"

#if !defined(CS_RELEASE_PROFILE)
#	include "Utils/Switches.h"

#	include <BasicTelemetry/Telemetry.h>

#	include <Windows.h>

#	include <atomic>
#	include <chrono>
#	include <cstring>
#	include <mutex>
#	include <string>
#	include <vector>
#endif

namespace UProfWindow
{
#if !defined(CS_RELEASE_PROFILE)
	namespace
	{
		// uProf's profile control, as its AMDProfileController library speaks it (uProf 6.0). That library finds the profiler
		// among the process's parents and reads a variable the CLI sets when it launches the program, so it fails when the CLI
		// attaches with --pid. The protocol itself works either way: each running collection holds a slot in a shared object,
		// and a request is the slot's state byte (1 paused, 0 running) followed by its StateChangeRequested event; the profiler
		// signals StateChangeProcessed once it has acted. Only a collection started with --start-paused listens.
		constexpr wchar_t kSharedObject[] = L"Global\\AMDPROFILER_CPUPROF_SHARED_OBJ";
		constexpr wchar_t kRequested[] = L"Global\\AMDTProfileControl_StateChangeRequested_%u";
		constexpr wchar_t kProcessed[] = L"Global\\AMDTProfileControl_StateChangeProcessed_%u";
		constexpr wchar_t kProfilerName[] = L"AMD Cpu Profiling";
		constexpr std::uint32_t kSlots = 8;
		constexpr std::size_t kSlotSize = 0x210;
		constexpr std::size_t kNameOffset = 2;
		constexpr std::size_t kPidOffset = 0x20C;
		// How often a missing collection is looked for again.
		constexpr auto kRetry = std::chrono::milliseconds(500);

		// Set once by Install, before any zone can open, and read without a lock after.
		std::vector<std::string> g_names;
		std::atomic<bool> g_active{ false };
		bool g_strict = false;

		// Everything below changes under the lock, so a pause on one thread cannot land after a resume on another that opened
		// the window again.
		std::mutex g_lock;
		std::uint32_t g_depth = 0;
		std::uint8_t* g_shared = nullptr;
		std::uint32_t g_slot = kSlots;
		std::uint32_t g_slotPid = 0;
		HANDLE g_requested = nullptr;
		HANDLE g_processed = nullptr;
		std::chrono::steady_clock::time_point g_nextLook{};
		std::uint64_t g_windows = 0;
		std::uint64_t g_missed = 0;
		double g_requestUs = 0.0;
		constexpr std::uint64_t kReportEvery = 2000;

		bool Named(std::string_view a_name) noexcept
		{
			for (const auto& name : g_names) {
				if (name == a_name)
					return true;
			}
			return false;
		}

		std::uint32_t SlotPid(std::uint32_t a_slot)
		{
			std::uint32_t pid;
			std::memcpy(&pid, g_shared + a_slot * kSlotSize + kPidOffset, sizeof(pid));
			return pid;
		}

		void DropSlot()
		{
			for (auto* handle : { &g_requested, &g_processed }) {
				if (*handle)
					CloseHandle(*handle);
				*handle = nullptr;
			}
			g_slot = kSlots;
			g_slotPid = 0;
		}

		// The running collection's slot, found again when its profiler changed; false while there is none.
		bool FindSlot()
		{
			if (g_slot < kSlots && SlotPid(g_slot) == g_slotPid)
				return true;
			DropSlot();
			const auto now = std::chrono::steady_clock::now();
			if (now < g_nextLook)
				return false;
			g_nextLook = now + kRetry;
			if (!g_shared) {
				const HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, kSharedObject);
				if (!mapping)
					return false;
				g_shared = static_cast<std::uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kSlots * kSlotSize));
				CloseHandle(mapping);
				if (!g_shared)
					return false;
			}
			for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
				const auto* name = reinterpret_cast<const wchar_t*>(g_shared + slot * kSlotSize + kNameOffset);
				if (std::wcsncmp(name, kProfilerName, std::size(kProfilerName)) != 0 || SlotPid(slot) == 0)
					continue;
				wchar_t eventName[96];
				swprintf_s(eventName, kRequested, slot);
				g_requested = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
				swprintf_s(eventName, kProcessed, slot);
				g_processed = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, eventName);
				if (!g_requested) {
					DropSlot();
					continue;
				}
				g_slot = slot;
				g_slotPid = SlotPid(slot);
				logger::info("[uProf] collection found: slot {}, profiler process {}", g_slot, g_slotPid);
				return true;
			}
			return false;
		}

		// Asks the collection to pause or run. Strict waits until it acted (at most 100 ms).
		void Request(bool a_paused)
		{
			const auto start = std::chrono::steady_clock::now();
			if (!FindSlot()) {
				++g_missed;
				return;
			}
			std::atomic_ref<std::uint8_t>(g_shared[g_slot * kSlotSize]).store(a_paused ? 1 : 0, std::memory_order_release);
			SetEvent(g_requested);
			if (g_strict && g_processed && WaitForSingleObject(g_processed, 100) == WAIT_OBJECT_0)
				ResetEvent(g_processed);
			g_requestUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
		}

		bool Hook(const basic_telemetry::Callsite& a_callsite, bool a_enter) noexcept
		{
			if (!a_enter) {
				Leave();
				return false;
			}
			return Enter(a_callsite.name);
		}
	}

	void Install()
	{
		g_names = Switches::List("CS_UPROF_WINDOW");
		if (g_names.empty())
			return;
		g_strict = Switches::On("CS_UPROF_STRICT");
		std::string list;
		for (const auto& name : g_names)
			list += (list.empty() ? "" : ", ") + name;
		logger::info("[uProf] profiling window: {} ({})", list, g_strict ? "strict" : "asynchronous");
		g_active.store(true, std::memory_order_release);
		basic_telemetry::SetScopeHook(&Hook);
	}

	bool Enter(std::string_view a_name) noexcept
	{
		if (!g_active.load(std::memory_order_acquire) || !Named(a_name))
			return false;
		const std::scoped_lock lock(g_lock);
		if (g_depth++ == 0)
			Request(false);
		return true;
	}

	void Leave() noexcept
	{
		const std::scoped_lock lock(g_lock);
		if (g_depth == 0)
			return;
		if (--g_depth == 0) {
			Request(true);
			if (++g_windows % kReportEvery == 0) {
				logger::info("[uProf] {} windows, {} requests with no collection to send them to; a request took {:.1f} us on average",
					g_windows, g_missed, g_requestUs / static_cast<double>(2 * g_windows));
			}
		}
	}
#else
	void Install() {}
	bool Enter(std::string_view) noexcept { return false; }
	void Leave() noexcept {}
#endif
}
