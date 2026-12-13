// The Havok world split's probes and reports: thread classes, the site table, the main thread's first world lock after a lane
// release, the CS_HAVOK_WATCH data breakpoints, the segment report and the physics.bodies test command.

#include "Simulation/Lane/Physics.h"
#include "Simulation/Lane/PhysicsInternal.h"

#include "RenderGraph/FrameAnchors.h"
#include "Scheduling/EngineJobs.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/PhysicsCost.h"
#include "Utils/AtomicStats.h"
#include "Utils/Hash.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <TlHelp32.h>

namespace Simulation::Physics
{
	using namespace detail;

	namespace
	{
		// ---- thread classes and the site table ----

		constexpr const char* kClassNames[kClasses] = { "step", "main front", "main tick", "lane job", "tail", "other" };

		// The threads seen in the "other" class, by id and name, for the report.
		std::mutex g_otherLock;
		std::unordered_map<DWORD, std::string> g_others;
		thread_local bool t_otherNoted = false;
		// CS's host and task workers run engine jobs outside EngineJobs' own job scope (oneTBB steals them): they count as lane jobs.
		thread_local bool t_csWorker = false;

		void NoteOther() noexcept
		{
			t_otherNoted = true;
			std::string name = "?";
			PWSTR description = nullptr;
			if (SUCCEEDED(::GetThreadDescription(::GetCurrentThread(), &description)) && description) {
				const int size = ::WideCharToMultiByte(CP_UTF8, 0, description, -1, nullptr, 0, nullptr, nullptr);
				if (size > 1) {
					name.assign(static_cast<std::size_t>(size - 1), ' ');
					::WideCharToMultiByte(CP_UTF8, 0, description, -1, name.data(), size, nullptr, nullptr);
				}
				::LocalFree(description);
			}
			if (name.starts_with("CS host worker") || name.starts_with("CS task worker")) {
				t_csWorker = true;
				return;
			}
			std::scoped_lock lock(g_otherLock);
			g_others.emplace(::GetCurrentThreadId(), std::move(name));
		}

		constexpr const char* kKindNames[kKinds] = { "lock read", "lock write", "keyframed drive", "SetLinearVelocity", "SetAngularVelocity", "SetPositionAndRotation",
			"FOCollisionListener contact", "telekinesis contact", "water (player)", "water (NPC)", "collision damage drain",
			"first main-thread lock after a lane release", "lock read held", "lock write held" };
	}

	namespace detail
	{
		Class ThreadClass() noexcept
		{
			if (t_inStep)
				return kStep;
			if (::FrameAnchors::IsMainThread())
				return g_mainTick ? kMainTick : kMainFront;
			if (!t_otherNoted)
				NoteOther();
			if (t_csWorker || Scheduling::EngineJobs::InJob())
				return Lane::TailOutstanding() ? kTail : kJob;
			return kOther;
		}

		Table g_sites;
		Table g_watchHits;
		// Probes: the stacks of the main thread's world locks taken beside a step (few), by their frames.
		std::mutex g_besideLock;
		std::unordered_map<std::uint64_t, std::pair<std::array<void*, 8>, std::uint64_t>> g_besideStacks;

		// ---- the main thread's first world lock after a lane release ----
		//
		// An estimate of what the main thread's first world lock after a lane pass's release waits for when the step runs beside it:
		// the last step proper's length less the gap from the release to the lock.

		std::atomic<std::uint64_t> g_lastStepNs{ 0 };   // the last lane step's step proper
		std::uint64_t g_releaseNs = 0;                   // the main thread's return from a lane pass's frame-job wait
		bool g_firstPending = false;

		void FirstMainLock(std::uint64_t a_at, std::uintptr_t a_caller, Class a_class)
		{
			g_firstPending = false;
			if (!Counting())
				return;
			auto& s = g_stats;
			const auto gap = a_at > g_releaseNs ? a_at - g_releaseNs : 0;
			const auto step = g_lastStepNs.load(std::memory_order_relaxed);
			s.firstWithLock.fetch_add(1, std::memory_order_relaxed);
			s.gapNs.fetch_add(gap, std::memory_order_relaxed);
			const auto wait = step > gap ? step - gap : 0;
			const double ms = wait / 1e6;
			const std::size_t bucket = wait == 0 ? 0 : ms < 0.1 ? 1 : ms < 0.5 ? 2 : ms < 1.0 ? 3 : ms < 2.0 ? 4 : 5;
			s.waitHist[bucket].fetch_add(1, std::memory_order_relaxed);
			if (wait) {
				s.waits.fetch_add(1, std::memory_order_relaxed);
				s.waitNs.fetch_add(wait, std::memory_order_relaxed);
				Util::AtomicMax(s.waitMaxNs, wait);
			}
			g_sites.Add(Key(a_caller, kFirstLock, Lane::MainOnlyPass(), a_class), wait);
		}

		// ---- the data-breakpoint watch (CS_HAVOK_WATCH) ----

		Watch g_watch;

		LONG CALLBACK OnWatchTrap(EXCEPTION_POINTERS* a_info)
		{
			if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
				return EXCEPTION_CONTINUE_SEARCH;
			auto* context = a_info->ContextRecord;
			const auto which = context->Dr6 & 0xF;
			if (!which)
				return EXCEPTION_CONTINUE_SEARCH;
			context->Dr6 = 0;
			if (Counting()) {
				const std::uint32_t index = (which & 1) ? 0 : (which & 2) ? 1 : (which & 4) ? 2 : 3;
				// The flag is "holds the world lock" (or is the step).
				g_watchHits.Add(Key(static_cast<std::uintptr_t>(context->Rip), index, t_lockDepth != 0 || t_inStep, ThreadClass()), 0);
			}
			return EXCEPTION_CONTINUE_EXECUTION;
		}
	}

	namespace
	{
		constexpr const char* kWatchNames[4] = { "player controller phantom", "player body", "NPC body", "Havok step time" };

		/** @brief A hkpRigidBody's translation (hkpEntity +0x150 motion, +0x20 motion state, +0x30 translation). */
		std::uintptr_t BodyTranslation(RE::bhkRigidBody* a_body)
		{
			auto* hk = a_body ? a_body->referencedObject.get() : nullptr;
			return hk ? reinterpret_cast<std::uintptr_t>(hk) + 0x1A0 : 0;
		}

		void CollectBodies(RE::NiAVObject* a_object, std::vector<RE::bhkRigidBody*>& a_out, std::size_t a_limit, int a_depth = 0)
		{
			if (!a_object || a_out.size() >= a_limit || a_depth > 32)
				return;
			if (auto* collision = a_object->GetCollisionObject()) {
				if (auto* body = collision->body.get() ? skyrim_cast<RE::bhkRigidBody*>(collision->body.get()) : nullptr)
					a_out.push_back(body);
			}
			if (auto* node = a_object->AsNode()) {
				for (auto& child : node->GetChildren())
					CollectBodies(child.get(), a_out, a_limit, a_depth + 1);
			}
		}

		/** @brief Main thread: the watched addresses now. */
		std::array<std::uintptr_t, 4> WatchAddresses()
		{
			std::array<std::uintptr_t, 4> out{};
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (player) {
				if (auto* proxy = skyrim_cast<RE::bhkCharProxyController*>(player->GetCharController())) {
					if (auto* hk = proxy->proxy.referencedObject.get())
						if (const auto phantom = *reinterpret_cast<std::uintptr_t*>(reinterpret_cast<std::uintptr_t>(hk) + 0x80))
							out[0] = phantom + 0x120;  // hkpShapePhantom +0xF0 motion state, +0x30 translation
				}
				std::vector<RE::bhkRigidBody*> bodies;
				CollectBodies(player->Get3D(false), bodies, 1);
				if (!bodies.empty())
					out[1] = BodyTranslation(bodies[0]);
			}
			if (auto* lists = RE::ProcessLists::GetSingleton()) {
				for (auto& handle : lists->highActorHandles) {
					auto actor = handle.get();
					if (!actor || actor.get() == player || !actor->Get3D())
						continue;
					std::vector<RE::bhkRigidBody*> bodies;
					CollectBodies(actor->Get3D(), bodies, 1);
					if (!bodies.empty()) {
						out[2] = BodyTranslation(bodies[0]);
						break;
					}
				}
			}
			out[3] = reinterpret_cast<std::uintptr_t>(g_frameDelta);
			return out;
		}

		/** @brief On its own thread: the data breakpoints on every thread of the process, the main one included. */
		void ArmWatch(std::array<std::uintptr_t, 4> a_addresses)
		{
			const DWORD self = ::GetCurrentThreadId();
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			std::uint64_t armed = 0;
			if (snapshot != INVALID_HANDLE_VALUE) {
				THREADENTRY32 entry{ .dwSize = sizeof(entry) };
				const DWORD process = GetCurrentProcessId();
				for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
					if (entry.th32OwnerProcessID != process || entry.th32ThreadID == self)
						continue;
					const HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
					if (!thread)
						continue;
					if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
						CONTEXT context{};
						context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
						if (GetThreadContext(thread, &context)) {
							DWORD64 dr7 = 0;
							for (std::uint32_t i = 0; i < 4; ++i) {
								const auto address = a_addresses[i] & ~std::uintptr_t{ 3 };
								(&context.Dr0)[i] = address;
								if (address)
									dr7 |= (1ull << (2 * i)) | (0xFull << (16 + 4 * i));  // local enable; read or write (11), 4 bytes (11)
							}
							context.Dr7 = dr7;
							if (SetThreadContext(thread, &context))
								++armed;
						}
						ResumeThread(thread);
					}
					CloseHandle(thread);
				}
				CloseHandle(snapshot);
			}
			g_watch.threads.store(armed, std::memory_order_relaxed);
			g_watch.arms.fetch_add(1, std::memory_order_relaxed);
			g_watch.arming.store(false, std::memory_order_release);
		}

		// ---- the report ----

		std::string Where(std::uintptr_t a_address)
		{
			if (!a_address)
				return "-";
			const auto base = REL::Module::get().base();
			if (a_address >= base && a_address < base + 0x4000000)
				return fmt::format("{:#x}", a_address - base + 0x140000000);
			HMODULE module = nullptr;
			char name[MAX_PATH] = "?";
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(a_address), &module))
				GetModuleFileNameA(module, name, MAX_PATH);
			std::string_view file(name);
			if (const auto slash = file.find_last_of("\\/"); slash != std::string_view::npos)
				file = file.substr(slash + 1);
			return fmt::format("{}+{:#x}", file, a_address - reinterpret_cast<std::uintptr_t>(module));
		}

		struct Row
		{
			std::uint64_t key, count, ns;
		};

		std::vector<Row> Rows(const Table& a_table)
		{
			std::vector<Row> rows;
			for (const auto& slot : a_table.slots) {
				const auto key = slot.key.load(std::memory_order_relaxed);
				const auto count = slot.count.load(std::memory_order_relaxed);
				if (key && count)
					rows.push_back({ key, count, slot.ns.load(std::memory_order_relaxed) });
			}
			std::ranges::sort(rows, [](const Row& a, const Row& b) { return a.count > b.count; });
			return rows;
		}
	}

	namespace detail
	{
		void MaybeArmWatch()
		{
			if (!g_watch.on || g_watch.arming.load(std::memory_order_acquire))
				return;
			const auto now = std::chrono::steady_clock::now();
			if (now < g_watch.next)
				return;
			g_watch.next = now + std::chrono::seconds(5);
			g_watch.addresses = WatchAddresses();
			g_watch.arming.store(true, std::memory_order_release);
			std::thread(ArmWatch, g_watch.addresses).detach();
		}

		void Dump(std::string_view a_why)
		{
			const double seconds = g_segmentTimed ? (std::min)(g_segmentSeconds, kSegmentSeconds) :
			                                        std::chrono::duration<double>(std::chrono::steady_clock::now() - g_segmentStart).count();
			const auto& s = g_stats;
			const auto per = [](std::uint64_t a_ns, std::uint64_t a_n) { return a_n ? a_ns / 1e6 / a_n : 0.0; };
			const auto steps = s.steps.load();
			logger::info("[Physics] segment '{}' ({}; {:.1f} s counted): {} steps ({:.1f}/s), step {:.3f} ms (max {:.3f}), {:.2f} psi steps a step, {} steps with a tail beside; "
						 "Cell animations {:.3f} ms ({} jobs), Ragdoll post physics {:.3f} ms ({} jobs); warm starts {} ({:.3f} ms); now: psi step {:.5f} s, step advance {:.5f} s",
				g_segment, a_why, seconds, steps, seconds > 0 ? steps / seconds : 0.0, per(s.stepNs.load(), steps), s.stepMaxNs.load() / 1e6,
				steps ? static_cast<double>(s.psi.load()) / steps : 0.0, s.tailBesideSteps.load(), per(s.cellNs.load(), s.cellJobs.load()), s.cellJobs.load(),
				per(s.ragdollNs.load(), s.ragdollJobs.load()), s.ragdollJobs.load(), s.warm.load(), per(s.warmNs.load(), s.warm.load()), *g_stepSize, *g_frameDelta);
			const auto mainOnly = s.mainOnly.load();
			logger::info("[Physics] segment '{}' fronts: {} passes, {} main-only; {} lane releases, {} followed by a main-thread world lock (gap {:.3f} ms); "
						 "a split step would wait {} times, {:.3f} ms mean, {:.3f} ms max, {:.4f} ms a main-only pass; waits 0/<0.1/<0.5/<1/<2/>=2 ms: {}/{}/{}/{}/{}/{}",
				g_segment, s.passes.load(), mainOnly, s.firstAfterStep.load(), s.firstWithLock.load(), per(s.gapNs.load(), s.firstWithLock.load()), s.waits.load(),
				per(s.waitNs.load(), s.waits.load()), s.waitMaxNs.load() / 1e6, per(s.waitNs.load(), mainOnly), s.waitHist[0].load(), s.waitHist[1].load(), s.waitHist[2].load(),
				s.waitHist[3].load(), s.waitHist[4].load(), s.waitHist[5].load());
			logger::info(
				"[Physics] segment '{}' input set ({}): {} drives queued, {} replaced, {} direct (no world), {} applied ({:.3f} ms a step), {} dropped, at most {} a step; "
				"{} applied with another step time than the call would have read; step time kept {} times, put back {}; body setters beside a step {}; collision damage entries drained {}; "
				"lane steps {:.3f} s, the steps advanced {:.3f} s, cap raised {} times",
				g_segment, g_queue ? "on" : "off", s.queued.load(), s.replaced.load(), s.direct.load(), s.applied.load(), per(s.applyNs.load(), steps), s.dropped.load(), s.setMax.load(),
				s.driveTimeDiffers.load(), s.timeKept.load(), s.timeRestored.load(), s.settersBeside.load(), s.drainEntries.load(), s.laneUs.load() / 1e6,
				s.advanceUs.load() / 1e6, s.capRaised.load());
			if (g_asyncSwitch) {
				logger::info(
					"[Physics] segment '{}' async ({}): {} steps in the tail; their start waited {} times ({:.3f} ms mean, {:.3f} ms max, "
					"{} opened by a join, {} by an idle main thread); player phases {} ({} waited, {:.4f} ms a pass, {:.3f} ms mean, {:.3f} ms max); main ticks {} ({} waited, {:.4f} ms a pass, "
					"{:.3f} ms mean, {:.3f} ms max); the step proper waited for a player phase or tick {} times ({:.3f} ms mean, {:.3f} ms max); Havok reads skipped beside a step {}; main-thread world locks beside a step {} ({:.3f} ms, probes only)",
					g_segment, g_asyncOn.load() ? "on" : "off: an unchecked Havok plugin is loaded", s.tailSteps.load(), s.gateWaits.load(), per(s.gateNs.load(), s.gateWaits.load()),
					s.gateMaxNs.load() / 1e6, s.gateAtJoin.load(), s.gateIdle.load(), s.fronts.load(), s.frontWaits.load(), per(s.frontWaitNs.load(), s.fronts.load()),
					per(s.frontWaitNs.load(), s.frontWaits.load()), s.frontWaitMaxNs.load() / 1e6, s.ticks.load(), s.tickWaits.load(), per(s.tickWaitNs.load(), s.ticks.load()),
					per(s.tickWaitNs.load(), s.tickWaits.load()), s.tickWaitMaxNs.load() / 1e6, s.stepStartWaits.load(), per(s.stepStartNs.load(), s.stepStartWaits.load()), s.stepStartMaxNs.load() / 1e6, s.quietMisses.load(), s.mainLocksBeside.load(), s.mainLockBesideNs.load() / 1e6);
			}
			if (g_probes) {
				// By kind and thread class.
				std::array<std::array<std::uint64_t, kClasses>, kKinds> counts{};
				std::array<std::array<std::uint64_t, kClasses>, kKinds> beside{};
				std::array<std::array<std::uint64_t, kClasses>, kKinds> ns{};
				const auto rows = Rows(g_sites);
				for (const auto& row : rows) {
					const auto kind = (row.key >> 4) & 0xF;
					const auto cls = row.key & 7;
					if (kind >= kKinds || cls >= kClasses)
						continue;
					counts[kind][cls] += row.count;
					ns[kind][cls] += row.ns;
					if (row.key & 8)
						beside[kind][cls] += row.count;
				}
				for (std::uint32_t k = 0; k < kKinds; ++k) {
					std::string line;
					for (std::uint32_t c = 0; c < kClasses; ++c)
						if (counts[k][c])
							line += fmt::format("{}{} {} ({} beside a step{})", line.empty() ? "" : ", ", kClassNames[c], counts[k][c], beside[k][c],
								k <= kWrite    ? fmt::format(", wait {:.3f} ms", ns[k][c] / 1e6) :
								k >= kReadHold ? fmt::format(", held {:.3f} ms", ns[k][c] / 1e6) :
												 std::string{});
					if (!line.empty())
						logger::info("[Physics] segment '{}' {}: {}", g_segment, kKindNames[k], line);
				}
				std::string top;
				std::size_t shown = 0;
				for (const auto& row : rows) {
					const auto kind = (row.key >> 4) & 0xF;
					if (kind > kPositionRotation && kind != kFirstLock && kind != kWriteHold)
						continue;
					top += fmt::format("\n  {} {} {}{}: {} ({:.3f} ms)", Where(static_cast<std::uintptr_t>(row.key >> 12)), kKindNames[kind], kClassNames[row.key & 7],
						(row.key & 8) ? (kind == kFirstLock ? " main-only pass" : " beside") : "", row.count, row.ns / 1e6);
					if (++shown == 60)
						break;
				}
				logger::info("[Physics] segment '{}' sites ({} lost):{}", g_segment, g_sites.lost.load(), top);
				std::string mainBeside;
				for (const auto& row : rows) {
					const auto kind = (row.key >> 4) & 0xF;
					const auto cls = row.key & 7;
					if ((row.key & 8) && (kind == kRead || kind == kWrite) && (cls == kMainFront || cls == kMainTick))
						mainBeside += fmt::format("\n  {} {} {}: {} ({:.3f} ms)", Where(static_cast<std::uintptr_t>(row.key >> 12)), kKindNames[kind], kClassNames[cls], row.count, row.ns / 1e6);
				}
				{
					std::scoped_lock guard(g_besideLock);
					for (const auto& [hash, entry] : g_besideStacks) {
						mainBeside += fmt::format("\n  stack x{}:", entry.second);
						for (auto* frame : entry.first)
							if (frame)
								mainBeside += " " + Where(reinterpret_cast<std::uintptr_t>(frame));
					}
					g_besideStacks.clear();
				}
				if (!mainBeside.empty())
					logger::info("[Physics] segment '{}' main-thread world locks beside a step:{}", g_segment, mainBeside);
				std::string others;
				{
					std::scoped_lock lock(g_otherLock);
					for (const auto& [id, name] : g_others)
						others += fmt::format("{}{} '{}'", others.empty() ? "" : ", ", id, name);
				}
				logger::info("[Physics] segment '{}' threads in the other class: {}", g_segment, others.empty() ? "none" : others);
			}
			if (g_watch.on) {
				std::string hits;
				std::size_t shown = 0;
				for (const auto& row : Rows(g_watchHits)) {
					const auto index = (row.key >> 4) & 0xF;
					hits += fmt::format("\n  {} {} {} {}: {}", Where(static_cast<std::uintptr_t>(row.key >> 12)), index < 4 ? kWatchNames[index] : "?", kClassNames[row.key & 7],
						(row.key & 8) ? "locked" : "UNLOCKED", row.count);
					if (++shown == 80)
						break;
				}
				logger::info("[Physics] segment '{}' watch ({} arms, {} threads; addresses {:#x} {:#x} {:#x} {:#x}):{}", g_segment, g_watch.arms.load(), g_watch.threads.load(),
					g_watch.addresses[0], g_watch.addresses[1], g_watch.addresses[2], g_watch.addresses[3], hits);
			}
			PhysicsCost::Report(g_segment);
			g_segmentDumped = true;
		}

		/** @brief "physics.bodies=<label>": every non-fixed body of the references within 4000 units, sorted, with a hash. */
		bool LogBodies(const std::string& a_label, std::string& a_error)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* tes = RE::TES::GetSingleton();
			auto* cell = player ? player->GetParentCell() : nullptr;
			auto* world = cell ? cell->GetbhkWorld() : nullptr;
			if (!player || !tes || !world) {
				a_error = "no player, cell or Havok world";
				return false;
			}
			struct Body
			{
				std::uint32_t form;
				std::uint32_t index;
				std::uint32_t type;
				float x, y, z;
			};
			std::vector<Body> bodies;
			auto* lock = reinterpret_cast<RE::BSReadWriteLock*>(reinterpret_cast<std::uintptr_t>(world) + 0xC598);
			lock->LockForRead();
			tes->ForEachReferenceInRange(player, 4000.0f, [&](RE::TESObjectREFR* a_ref) {
				std::vector<RE::bhkRigidBody*> found;
				CollectBodies(a_ref ? a_ref->Get3D() : nullptr, found, 64);
				for (std::uint32_t i = 0; i < found.size(); ++i) {
					const auto at = BodyTranslation(found[i]);
					if (!at)
						continue;
					const auto type = *reinterpret_cast<const std::uint8_t*>(reinterpret_cast<std::uintptr_t>(found[i]->referencedObject.get()) + 0x150 + 0x10);
					if (type == 5)  // fixed
						continue;
					const auto* p = reinterpret_cast<const float*>(at);
					bodies.push_back({ a_ref->GetFormID(), i, type, p[0], p[1], p[2] });
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			lock->UnlockForRead();
			std::ranges::sort(bodies, [](const Body& a, const Body& b) { return a.form != b.form ? a.form < b.form : a.index < b.index; });
			Util::Fnv1a hash;
			std::string lines;
			for (const auto& body : bodies) {
				for (const float v : { body.x, body.y, body.z })
					hash.Mix(std::bit_cast<std::uint32_t>(v));
				lines += fmt::format("\n  {:08X}#{} type {} {:.5f} {:.5f} {:.5f}", body.form, body.index, body.type, body.x, body.y, body.z);
			}
			logger::info("[Physics] bodies '{}': {} bodies, hash {:016x}{}", a_label, bodies.size(), hash.Value(), lines);
			return true;
		}
	}
}
