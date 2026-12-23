// CS_REF_WATCH=1. Once a second the main thread reads the count of every reference in the engine's handle table. A reference whose
// count rises over several samples in a row is a climber: it is logged, and a data breakpoint on its count then records
// who changes it, by call stack and direction, so the taker with no matching release shows. CS_REF_WATCH_FORM (hex) watches one
// reference's count from the start instead.

#include "Diagnostics/RefWatch.h"

#include "EnginePorts/MainTick.h"
#include "Simulation/Lane/Lane.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <TlHelp32.h>

namespace Diagnostics::RefWatch
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		using Table = RE::BSPointerHandleManager<void>;
		constexpr std::uint32_t kCountMask = RE::BSHandleRefObject::kRefCountMask;
		constexpr std::size_t kFrames = 12;
		constexpr std::uint32_t kClimbSamples = 5;  // rises in a row, with none of the samples below the one before
		constexpr std::uint32_t kClimbLeast = 5;    // and at least this much in all

		struct Track
		{
			std::uint32_t entry = 0;  // the table entry's bits: another object in the slot starts over
			std::uint16_t last = 0;
			std::uint16_t base = 0;  // the count where the present climb began
			std::uint16_t rises = 0;
			std::uint16_t reported = 0;
		};
		std::vector<Track> g_tracks;
		std::uint64_t g_samples = 0, g_climbers = 0;
		std::uint32_t g_highest = 0;

		// The watched count's address, 0: none.
		std::atomic<std::uintptr_t> g_watched{ 0 };
		std::string g_watchedName;
		std::uint32_t g_watchedStart = 0;

		struct Key
		{
			std::array<std::uintptr_t, kFrames> frames{};
			bool operator==(const Key&) const = default;
		};
		struct KeyHash
		{
			std::size_t operator()(const Key& a_key) const noexcept
			{
				std::size_t h = 0;
				for (auto f : a_key.frames)
					h = h * 1099511628211ull ^ f;
				return h;
			}
		};
		std::mutex g_mutex;  // the vectored handler takes it; nothing that holds it changes a watched count
		std::unordered_map<Key, std::uint64_t, KeyHash> g_stacks;
		std::atomic<std::uint64_t> g_hits{ 0 };

		LONG CALLBACK OnTrap(EXCEPTION_POINTERS* a_info)
		{
			if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
				return EXCEPTION_CONTINUE_SEARCH;
			auto* context = a_info->ContextRecord;
			if (!(context->Dr6 & 0x1))
				return EXCEPTION_CONTINUE_SEARCH;
			context->Dr6 = 0;
			Key key;
			CONTEXT walk = *context;
			key.frames[0] = walk.Rip;
			for (std::size_t i = 1; i < kFrames; ++i) {
				DWORD64 imageBase = 0;
				auto* function = RtlLookupFunctionEntry(walk.Rip, &imageBase, nullptr);
				if (!function) {
					walk.Rip = *reinterpret_cast<DWORD64*>(walk.Rsp);
					walk.Rsp += 8;
				} else {
					void* handlerData = nullptr;
					DWORD64 establisher = 0;
					RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, walk.Rip, function, &walk, &handlerData, &establisher, nullptr);
				}
				if (!walk.Rip)
					break;
				key.frames[i] = walk.Rip;
			}
			g_hits.fetch_add(1, std::memory_order_relaxed);
			std::scoped_lock lock(g_mutex);
			++g_stacks[key];
			return EXCEPTION_CONTINUE_EXECUTION;
		}

		/** @brief Sets DR0 to the watched count on every thread but this one. Its own thread, each second, for threads made since. */
		void ArmLoop()
		{
			for (;; std::this_thread::sleep_for(std::chrono::seconds(1))) {
				const auto address = g_watched.load(std::memory_order_acquire);
				if (!address)
					continue;
				std::vector<DWORD> threads;
				threads.reserve(512);
				const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
				if (snapshot == INVALID_HANDLE_VALUE)
					continue;
				THREADENTRY32 entry{ .dwSize = sizeof(entry) };
				const DWORD process = GetCurrentProcessId(), self = GetCurrentThreadId();
				for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry))
					if (entry.th32OwnerProcessID == process && entry.th32ThreadID != self)
						threads.push_back(entry.th32ThreadID);
				CloseHandle(snapshot);
				for (const auto id : threads) {
					const HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, id);
					if (!thread)
						continue;
					// Nothing between the suspend and the resume allocates or locks.
					if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
						CONTEXT context{};
						context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
						if (GetThreadContext(thread, &context) && context.Dr0 != address) {
							context.Dr0 = address;
							context.Dr7 = 1ull | (0xDull << 16);  // local enable; a write (01) of 4 bytes (11)
							SetThreadContext(thread, &context);
						}
						ResumeThread(thread);
					}
					CloseHandle(thread);
				}
			}
		}

		std::string Frame(std::uintptr_t a_rip)
		{
			HMODULE module = nullptr;
			char name[MAX_PATH] = "?";
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(a_rip), &module))
				GetModuleFileNameA(module, name, MAX_PATH);
			std::string_view file(name);
			const auto slash = file.find_last_of("\\/");
			file = file.substr(slash == std::string_view::npos ? 0 : slash + 1);
			if (module == reinterpret_cast<HMODULE>(REL::Module::get().base()))
				return fmt::format("game {:#x}", a_rip - REL::Module::get().base() + 0x140000000);
			return fmt::format("{}+{:#x}", file, a_rip - reinterpret_cast<std::uintptr_t>(module));
		}

		/** @brief Whether the instruction that ended at a_rip added to the count: `lock inc`, not the `lock xadd` and `lock dec` of a release. */
		const char* Direction(std::uintptr_t a_rip)
		{
			// lock inc dword [reg+disp8]: F0 FF /0 disp8, with an optional REX after the lock.
			const auto* end = reinterpret_cast<const std::uint8_t*>(a_rip);
			if (end[-3] == 0xFF)
				return ((end[-2] >> 3) & 7) == 0 ? "+1" : "-1";
			return "xadd or other";
		}

		std::string Describe(RE::TESObjectREFR* a_ref)
		{
			const auto* base = a_ref->GetBaseObject();
			return fmt::format("{:08X} '{}' (type {}, base {:08X})", a_ref->GetFormID(), a_ref->GetDisplayFullName() ? a_ref->GetDisplayFullName() : "", std::to_underlying(a_ref->GetFormType()),
				base ? base->GetFormID() : 0);
		}

		void Watch(RE::TESObjectREFR* a_ref, std::uint32_t a_count)
		{
			if (g_watched.load(std::memory_order_relaxed))
				return;
			g_watchedName = Describe(a_ref);
			g_watchedStart = a_count;
			logger::info("[RefWatch] recording who changes the count of {}, now {}", g_watchedName, a_count);
			g_watched.store(reinterpret_cast<std::uintptr_t>(a_ref) + 0x28, std::memory_order_release);
		}

		void LogStacks(std::string_view a_when)
		{
			const auto address = g_watched.load(std::memory_order_relaxed);
			if (!address)
				return;
			std::vector<std::pair<Key, std::uint64_t>> sorted;
			{
				std::scoped_lock lock(g_mutex);
				sorted.assign(g_stacks.begin(), g_stacks.end());
			}
			std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second > b.second; });
			std::string out = fmt::format("[RefWatch] {}: {}: count {} when the recording began, {} changes from {} stacks:", a_when, g_watchedName, g_watchedStart, g_hits.load(), sorted.size());
			for (std::size_t i = 0; i < sorted.size() && i < 60; ++i) {
				out += fmt::format("\n  {} times {}:", sorted[i].second, Direction(sorted[i].first.frames[0]));
				for (auto f : sorted[i].first.frames)
					if (f)
						out += " < " + Frame(f);
			}
			logger::info("{}", out);
		}

		void Sample()
		{
			const auto entries = Table::GetHandleEntries();
			if (g_tracks.empty())
				g_tracks.resize(entries.size());
			++g_samples;
			static const auto form = static_cast<RE::FormID>(std::strtoul(Switches::Value("CS_REF_WATCH_FORM").c_str(), nullptr, 16));
			std::array<std::pair<std::uint32_t, std::uint32_t>, 5> top{};  // count, index
			std::uint32_t live = 0;
			for (std::uint32_t i = 0; i < entries.size(); ++i) {
				auto& entry = entries[i];
				auto& track = g_tracks[i];
				if (!entry.IsInUse() || !entry.pointer) {
					track = {};
					continue;
				}
				++live;
				const auto bits = entry.handleEntryBits.underlying() & ~0xFFFFFu;
				const auto count = entry.pointer->_refCount & kCountMask;
				if (count > top.back().first) {
					top.back() = { count, i };
					std::ranges::sort(top, std::greater{});
				}
				if (track.entry != bits || count < track.last || count == 0) {
					track = { .entry = bits, .last = static_cast<std::uint16_t>(count), .base = static_cast<std::uint16_t>(count) };
				} else if (count > track.last) {
					track.last = static_cast<std::uint16_t>(count);
					++track.rises;
				}
				auto* ref = static_cast<RE::TESObjectREFR*>(entry.pointer.get());
				if (form && ref->GetFormID() == form)
					Watch(ref, count);
				if (track.rises >= kClimbSamples && count >= track.base + kClimbLeast && count >= track.reported + 16u) {
					g_climbers += track.reported == 0;
					logger::warn("[RefWatch] climbing: {} from {} to {} in {} rises, {} lane joins", Describe(ref), track.base, count, track.rises, Simulation::Lane::TailJoins());
					track.reported = static_cast<std::uint16_t>(count);
					Watch(ref, count);
				}
			}
			g_highest = std::max(g_highest, top[0].first);
			if (g_samples % 10 == 0) {
				std::string text;
				for (const auto& [count, index] : top)
					if (count)
						if (auto& pointer = entries[index].pointer)
							text += fmt::format("; {} {}", count, Describe(static_cast<RE::TESObjectREFR*>(pointer.get())));
				logger::info("[RefWatch] sample {}: {} references with a handle, {} climbers so far, {} lane joins; highest counts{}", g_samples, live, g_climbers, Simulation::Lane::TailJoins(), text);
				LogStacks("so far");
			}
		}

		void Tick()
		{
			static auto last = Clock::now();
			const auto now = Clock::now();
			auto* player = RE::PlayerCharacter::GetSingleton();  // engine-read: the main thread's tick, only to wait for a loaded world
			if (now - last < std::chrono::seconds(1) || !player || !player->Is3DLoaded())
				return;
			last = now;
			Sample();
		}
	}

	void Install()
	{
		if (!Switches::On("CS_REF_WATCH"))
			return;
		if (!AddVectoredExceptionHandler(1, &OnTrap) || !RenderGraph::Engine::MainTick::Add("the reference watch", Tick)) {
			logger::warn("[RefWatch] could not be installed; off");
			return;
		}
		std::thread(ArmLoop).detach();
		::Testing::RegisterExitReport([] {
			logger::info("[RefWatch] exit: {} samples, {} climbers, highest count {}", g_samples, g_climbers, g_highest);
			LogStacks("exit");
		});
		logger::info("[RefWatch] on: the counts of all references with a handle, once a second");
	}
}
