// CS_SIM_LIST_WATCH=1: finds who writes an actor's timed list (LOADED_REF_DATA's first array) while the lane's tail runs.
//
// The list is counted down and pruned by AE 20122, which the actor animation job (AE 41453, list 5) calls for each actor. A crash
// in its removal (a negative element count) showed a second writer racing it. The watch puts data breakpoints on the list sizes
// of up to four actors near the player, on every thread, and tracks which thread is inside 20122 for which actor. Each write is
// counted by its call stack, its thread (main, engine job, other), whether the tail was outstanding, and whether another thread
// was inside 20122 for the same actor at the time (a race). Every call to the 3D data's release (AE 19858) is hooked too: a release
// beside the tail outside its jobs frees a list 20122 may be walking, for any actor. New stacks are logged as they appear, so a crash does not lose them.
// AE only (1.6.1170 and 1.7.104 share the call site).

#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/LaneInternal.h"

#include "RenderGraph/Engine/MainTick.h"
#include "Scheduling/EngineJobs.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <TlHelp32.h>

namespace Simulation::Lane::detail::ListWatch
{
	namespace
	{
		constexpr std::size_t kTargets = 4;
		constexpr std::size_t kFrames = 14;
		constexpr std::size_t kInside = 128;

		// Who is inside 20122 now: thread id and actor. A slot is taken by CAS on the thread id.
		struct Inside
		{
			std::atomic<DWORD> thread{ 0 };
			std::atomic<const void*> actor{ nullptr };
		};
		std::array<Inside, kInside> g_inside;
		std::atomic<std::uint64_t> g_calls{ 0 }, g_doubleUpdates{ 0 };

		// The watched actors and the size fields' addresses (DR0-DR3). Written by the main thread before an arm.
		struct Target
		{
			const RE::Actor* actor = nullptr;
			const void* loaded = nullptr;
			std::string name;
		};
		std::array<Target, kTargets> g_targets;
		std::array<std::atomic<std::uintptr_t>, kTargets> g_watched{};  // the size field of each target, 0: none
		std::array<std::atomic<const void*>, kTargets> g_watchedActor{};

		// A write: thread kind, tail outstanding, raced.
		enum Kind : std::uint32_t
		{
			kMain = 0,
			kJob = 1,
			kOther = 2
		};
		struct Key
		{
			std::array<std::uintptr_t, kFrames> frames{};
			std::uint32_t kind = 0;
			bool tail = false;
			bool raced = false;
			bool operator==(const Key&) const = default;
		};
		struct KeyHash
		{
			std::size_t operator()(const Key& a_key) const noexcept
			{
				std::size_t h = a_key.kind * 31u + a_key.tail * 7u + a_key.raced;
				for (auto f : a_key.frames)
					h = h * 1099511628211ull ^ f;
				return h;
			}
		};
		struct Record
		{
			std::uint64_t hits = 0;
			bool logged = false;
			std::string lastActor;
		};
		std::mutex g_mutex;  // the VEH takes it; nothing that holds it writes a watched list
		std::unordered_map<Key, Record, KeyHash> g_stacks;
		std::atomic<std::uint64_t> g_hits{ 0 }, g_races{ 0 }, g_beside{ 0 };
		std::atomic<std::uint64_t> g_releases{ 0 }, g_releasesBeside{ 0 }, g_releasesRaced{ 0 };  // AE 19858 calls (below)
		std::atomic<DWORD> g_mainThread{ 0 };

		// The arming thread.
		std::mutex g_armMutex;
		std::condition_variable g_armWake;
		bool g_armRequested = false;
		std::atomic<std::uint64_t> g_arms{ 0 }, g_armedThreads{ 0 };

		using UpdateFn = void (*)(RE::Actor*);
		UpdateFn g_update = nullptr;

		struct InsideScope
		{
			Inside* slot = nullptr;
			explicit InsideScope(const void* a_actor)
			{
				const auto self = GetCurrentThreadId();
				for (auto& s : g_inside) {
					DWORD expected = 0;
					if (s.thread.compare_exchange_strong(expected, self, std::memory_order_acq_rel)) {
						s.actor.store(a_actor, std::memory_order_release);
						slot = &s;
						return;
					}
				}
			}
			~InsideScope()
			{
				if (slot) {
					slot->actor.store(nullptr, std::memory_order_release);
					slot->thread.store(0, std::memory_order_release);
				}
			}
		};

		/** @brief Another thread is inside 20122 for a_actor. */
		bool OtherInside(const void* a_actor, DWORD a_self)
		{
			for (auto& s : g_inside) {
				const auto thread = s.thread.load(std::memory_order_acquire);
				if (thread && thread != a_self && s.actor.load(std::memory_order_acquire) == a_actor)
					return true;
			}
			return false;
		}

		/** @brief The animation job's call to 20122 (AE 41453 +0x69). */
		void UpdateThunk(RE::Actor* a_actor)
		{
			g_calls.fetch_add(1, std::memory_order_relaxed);
			if (OtherInside(a_actor, GetCurrentThreadId()))
				g_doubleUpdates.fetch_add(1, std::memory_order_relaxed);
			const InsideScope scope(a_actor);
			g_update(a_actor);
		}

		LONG CALLBACK OnTrap(EXCEPTION_POINTERS* a_info)
		{
			if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
				return EXCEPTION_CONTINUE_SEARCH;
			auto* context = a_info->ContextRecord;
			const auto which = context->Dr6 & 0xF;
			if (!which)
				return EXCEPTION_CONTINUE_SEARCH;
			context->Dr6 = 0;
			const std::size_t index = (which & 1) ? 0 : (which & 2) ? 1 : (which & 4) ? 2 : 3;
			const auto* actor = g_watchedActor[index].load(std::memory_order_acquire);
			const auto self = GetCurrentThreadId();
			Key key;
			key.kind = self == g_mainThread.load(std::memory_order_relaxed) ? kMain : Scheduling::EngineJobs::InJob() ? kJob : kOther;
			key.tail = TailOutstanding();
			// A write by a thread that is not inside 20122 for this actor while another thread is: the crash's race.
			bool selfInside = false;
			for (auto& s : g_inside)
				if (s.thread.load(std::memory_order_acquire) == self && s.actor.load(std::memory_order_acquire) == actor)
					selfInside = true;
			key.raced = actor && !selfInside && OtherInside(actor, self);
			// The writer's own frames: the faulting instruction, then a walk from the trap's context.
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
			if (key.raced)
				g_races.fetch_add(1, std::memory_order_relaxed);
			if (key.kind != kJob && key.tail)
				g_beside.fetch_add(1, std::memory_order_relaxed);
			{
				std::scoped_lock lock(g_mutex);
				auto& record = g_stacks[key];
				++record.hits;
			}
			return EXCEPTION_CONTINUE_EXECUTION;
		}

		/** @brief Sets DR0-DR3 to the watched size fields on every thread but this one. The arming thread. */
		void ArmAll()
		{
			std::array<std::uintptr_t, kTargets> addresses{};
			for (std::size_t i = 0; i < kTargets; ++i)
				addresses[i] = g_watched[i].load(std::memory_order_acquire);
			DWORD64 dr7 = 0;
			for (std::size_t i = 0; i < kTargets; ++i)
				if (addresses[i])
					dr7 |= (1ull << (2 * i)) | (0xDull << (16 + 4 * i));  // local enable; RW 01 (write), LEN 11 (4 bytes)
			std::vector<DWORD> threads;
			threads.reserve(512);
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snapshot == INVALID_HANDLE_VALUE)
				return;
			THREADENTRY32 entry{ .dwSize = sizeof(entry) };
			const DWORD process = GetCurrentProcessId(), self = GetCurrentThreadId();
			for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry))
				if (entry.th32OwnerProcessID == process && entry.th32ThreadID != self)
					threads.push_back(entry.th32ThreadID);
			CloseHandle(snapshot);
			std::uint64_t armed = 0;
			for (const auto id : threads) {
				const HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, id);
				if (!thread)
					continue;
				// Nothing between the suspend and the resume allocates or locks.
				if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
					CONTEXT context{};
					context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
					if (GetThreadContext(thread, &context)) {
						context.Dr0 = addresses[0];
						context.Dr1 = addresses[1];
						context.Dr2 = addresses[2];
						context.Dr3 = addresses[3];
						context.Dr7 = dr7;
						if (SetThreadContext(thread, &context))
							++armed;
					}
					ResumeThread(thread);
				}
				CloseHandle(thread);
			}
			g_arms.fetch_add(1, std::memory_order_relaxed);
			g_armedThreads.store(armed, std::memory_order_relaxed);
		}

		void ArmLoop()
		{
			for (;;) {
				std::unique_lock lock(g_armMutex);
				g_armWake.wait(lock, [] { return g_armRequested; });
				g_armRequested = false;
				lock.unlock();
				ArmAll();
			}
		}

		void RequestArm()
		{
			{
				std::scoped_lock lock(g_armMutex);
				g_armRequested = true;
			}
			g_armWake.notify_one();
		}

		const void* LoadedOf(const RE::Actor* a_actor) { return *reinterpret_cast<void* const*>(reinterpret_cast<std::uintptr_t>(a_actor) + 0x68); }
		std::uint32_t ListSize(const void* a_loaded) { return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<std::uintptr_t>(a_loaded) + 0x10); }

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

		const char* KindName(std::uint32_t a_kind) { return a_kind == kMain ? "main" : a_kind == kJob ? "engine job" : "other"; }

		std::string StackLine(const Key& a_key, const Record& a_record)
		{
			std::string out = fmt::format("{} hits, {} thread, tail {}, {}; last actor {}:", a_record.hits, KindName(a_key.kind), a_key.tail ? "outstanding" : "joined",
				a_key.raced ? "RACED (another thread inside 20122 for the actor)" : "no race", a_record.lastActor);
			for (auto f : a_key.frames)
				if (f)
					out += "\n      " + Frame(f);
			return out;
		}

		/** @brief Main thread, every tick: keeps the targets, logs new stacks, reports every 10 s. */
		void Tick()
		{
			using clock = std::chrono::steady_clock;
			static auto lastPick = clock::time_point{}, lastReport = clock::now();
			g_mainThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
			const auto now = clock::now();
			// New stacks, logged once each.
			{
				std::vector<std::string> lines;
				{
					std::scoped_lock lock(g_mutex);
					for (auto& [key, record] : g_stacks)
						if (!record.logged) {
							record.logged = true;
							lines.push_back(StackLine(key, record));
						}
				}
				for (const auto& line : lines)
					logger::info("[ListWatch] new writer stack: {}", line);
			}
			if (now - lastPick >= std::chrono::seconds(2)) {
				lastPick = now;
				auto* lists = RE::ProcessLists::GetSingleton();
				auto* player = RE::PlayerCharacter::GetSingleton();
				if (!lists || !player)
					return;
				// Actors with entries first, then the nearest; a target is kept while its 3D data stays.
				struct Candidate
				{
					RE::Actor* actor;
					const void* loaded;
					std::uint32_t size;
					float distance;
				};
				std::vector<Candidate> candidates;
				for (auto& handle : lists->highActorHandles) {
					auto actor = handle.get();
					if (!actor)
						continue;
					const auto* loaded = LoadedOf(actor.get());
					if (!loaded)
						continue;
					candidates.push_back({ actor.get(), loaded, ListSize(loaded), actor->GetPosition().GetDistance(player->GetPosition()) });
				}
				std::ranges::sort(candidates, [](const Candidate& a, const Candidate& b) { return (a.size > 0) != (b.size > 0) ? a.size > 0 : a.distance < b.distance; });
				std::uint32_t withEntries = 0;
				for (const auto& c : candidates)
					withEntries += c.size > 0;
				bool changed = false;
				for (std::size_t i = 0; i < kTargets; ++i) {
					const Candidate* pick = i < candidates.size() ? &candidates[i] : nullptr;
					const auto* actor = pick ? pick->actor : nullptr;
					const auto* loaded = pick ? pick->loaded : nullptr;
					if (g_targets[i].actor != actor || g_targets[i].loaded != loaded) {
						changed = true;
						g_targets[i] = { actor, loaded, actor ? fmt::format("{} {:08X}", actor->GetName(), actor->GetFormID()) : std::string{} };
						g_watchedActor[i].store(actor, std::memory_order_release);
						g_watched[i].store(loaded ? reinterpret_cast<std::uintptr_t>(loaded) + 0x10 : 0, std::memory_order_release);
					}
				}
				{
					std::scoped_lock lock(g_mutex);
					// Names for the report; the VEH cannot read them safely.
					for (auto& [key, record] : g_stacks)
						if (record.lastActor.empty())
							record.lastActor = "(unnamed)";
				}
				// Re-arm on a change, and every pick for threads made since.
				RequestArm();
				if (now - lastReport >= std::chrono::seconds(10)) {
					lastReport = now;
					std::string names;
					for (const auto& t : g_targets)
						if (t.actor)
							names += (names.empty() ? "" : ", ") + t.name;
					logger::info("[ListWatch] {} high actors, {} with timed entries; targets: {}{}; {} writes ({} by non-job threads beside the tail, {} RACED), 20122 calls {}, "
								 "double updates {}; 3D releases {} ({} beside the tail outside its jobs, {} RACED); {} arms, {} threads armed",
						candidates.size(), withEntries, names.empty() ? "none" : names, changed ? " (changed)" : "", g_hits.load(), g_beside.load(), g_races.load(), g_calls.load(),
						g_doubleUpdates.load(), g_releases.load(), g_releasesBeside.load(), g_releasesRaced.load(), g_arms.load(), g_armedThreads.load());
				}
			}
		}

		// The 3D data's release (AE 19858: swaps the ref's +0x68 to null, destroys the list, frees the block), from each of its callers.
		// A release beside the tail, outside its jobs, frees the list 20122 may be walking.
		using ReleaseFn = void (*)(RE::TESObjectREFR*);
		struct ReleaseSite
		{
			std::uint64_t id;
			std::ptrdiff_t offset;
			const char* name;
			ReleaseFn original = nullptr;
		};
		std::array<ReleaseSite, 6> g_releaseSites{ {
			{ 19731, 0x93, "Set3D's release (AE 19731)" },
			{ 19501, 0x125, "AE 19501" },
			{ 19937, 0x99, "the ref's destructor (AE 19937)" },
			{ 19502, 0x331, "AE 19502" },
			{ 19500, 0x92, "AE 19500" },
			{ 19503, 0x6E, "AE 19503" },
		} };

		void RecordRelease(std::size_t a_site, RE::TESObjectREFR* a_ref)
		{
			g_releases.fetch_add(1, std::memory_order_relaxed);
			const bool job = Scheduling::EngineJobs::InJob();
			const bool tail = TailOutstanding();
			if (!tail || job || !a_ref || !LoadedOf(reinterpret_cast<const RE::Actor*>(a_ref)))
				return;
			const auto self = GetCurrentThreadId();
			Key key;
			key.kind = self == g_mainThread.load(std::memory_order_relaxed) ? kMain : kOther;
			key.tail = true;
			key.raced = OtherInside(a_ref, self);
			void* frames[kFrames]{};
			const auto n = RtlCaptureStackBackTrace(1, static_cast<DWORD>(kFrames), frames, nullptr);
			for (USHORT i = 0; i < n; ++i)
				key.frames[i] = reinterpret_cast<std::uintptr_t>(frames[i]);
			g_releasesBeside.fetch_add(1, std::memory_order_relaxed);
			if (key.raced)
				g_releasesRaced.fetch_add(1, std::memory_order_relaxed);
			std::scoped_lock lock(g_mutex);
			auto& record = g_stacks[key];
			++record.hits;
			if (record.lastActor.empty() || record.lastActor == "(unnamed)")
				record.lastActor = fmt::format("{:08X} via {}", a_ref->GetFormID(), g_releaseSites[a_site].name);
		}

		template <std::size_t I>
		void ReleaseThunk(RE::TESObjectREFR* a_ref)
		{
			RecordRelease(I, a_ref);
			g_releaseSites[I].original(a_ref);
		}

		template <std::size_t I>
		void HookRelease(SKSE::Trampoline& a_trampoline, std::uintptr_t a_release)
		{
			auto& site = g_releaseSites[I];
			const auto at = REL::ID(site.id).address() + site.offset;
			if (*reinterpret_cast<const std::uint8_t*>(at) != 0xE8 || at + 5 + *reinterpret_cast<const std::int32_t*>(at + 1) != a_release) {
				logger::warn("[ListWatch] {}: no call to the release at +{:#x}; not watched", site.name, site.offset);
				return;
			}
			site.original = reinterpret_cast<ReleaseFn>(a_trampoline.write_call<5>(at, &ReleaseThunk<I>));
		}

		void ExitReport()
		{
			std::vector<std::pair<Key, Record>> sorted;
			{
				std::scoped_lock lock(g_mutex);
				sorted.assign(g_stacks.begin(), g_stacks.end());
			}
			std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.hits > b.second.hits; });
			std::string out = fmt::format("[ListWatch] exit: {} writes, {} by non-job threads beside the tail, {} RACED; 20122 calls {}, double updates {}; 3D releases {}, {} beside the tail "
										  "outside its jobs, {} RACED; stacks:",
				g_hits.load(), g_beside.load(), g_races.load(), g_calls.load(), g_doubleUpdates.load(), g_releases.load(), g_releasesBeside.load(), g_releasesRaced.load());
			for (const auto& [key, record] : sorted)
				out += "\n  " + StackLine(key, record);
			logger::info("{}", out);
		}
	}

	void Install()
	{
		if (!Switches::On("CS_SIM_LIST_WATCH"))
			return;
		if (!REL::Module::IsAE()) {
			logger::warn("[ListWatch] AE only; off");
			return;
		}
		const auto site = REL::ID(41453).address() + 0x69;
		const auto target = REL::ID(20122).address();
		if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8 || site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1) != target) {
			logger::warn("[ListWatch] the animation job's call to 20122 is not at +0x69 (another plugin?); off");
			return;
		}
		static SKSE::Trampoline trampoline("CS list watch");
		trampoline.create(256);
		g_update = reinterpret_cast<UpdateFn>(trampoline.write_call<5>(site, &UpdateThunk));
		const auto release = REL::ID(19858).address();
		[&]<std::size_t... I>(std::index_sequence<I...>) { (HookRelease<I>(trampoline, release), ...); }(std::make_index_sequence<6>{});
		if (!AddVectoredExceptionHandler(1, &OnTrap)) {
			logger::warn("[ListWatch] no vectored handler; off");
			return;
		}
		std::thread(ArmLoop).detach();
		if (!RenderGraph::Engine::MainTick::Add("the list watch", Tick)) {
			logger::warn("[ListWatch] the frame-job wait is not hooked; off");
			return;
		}
		::Testing::RegisterExitReport(ExitReport);
		logger::info("[ListWatch] on: data breakpoints on the timed-list sizes of 4 actors near the player, on every thread; 20122 calls tracked");
	}
}
