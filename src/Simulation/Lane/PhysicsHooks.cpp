#include "Simulation/Lane/Physics.h"
#include "Simulation/Lane/PhysicsInternal.h"
#include "Snapshot/Holders.h"

#include "Compat/Compat.h"
#include "Compat/ImprovedCamera.h"
#include "Compat/Precision.h"

#include "EnginePorts/MainTick.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Simulation/Lane/Lane.h"

#include <atomic>
#include <bit>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace Simulation::Physics
{
	using namespace detail;

	namespace
	{
		thread_local std::uint32_t t_stepDepth = 0;

		std::mutex g_releaseLock;
		std::vector<RE::bhkRigidBody*> g_release;
		[[maybe_unused]] const bool g_physicsHolders = ::Snapshot::Holders::Register({ .name = "Physics.ReleaseQueue", .bound = ::Snapshot::Holders::Bound::Frame, .side = ::Snapshot::Holders::Side::Any, .count = [] {
																						  std::scoped_lock lock(g_releaseLock);
																						  return ::Snapshot::Holders::Count{ .items = g_release.size() };
																					  },
			.holds = "a rigid body reference a Havok step's apply took, let go on the main thread when no step runs" });

		[[maybe_unused]] const bool g_inputSetHolder = ::Snapshot::Holders::Register({ .name = "Physics.InputSet", .bound = ::Snapshot::Holders::Bound::Frame, .side = ::Snapshot::Holders::Side::Any, .count = [] {
																						  std::scoped_lock lock(g_setLock);
																						  return ::Snapshot::Holders::Count{ .items = g_set.size() };
																					  },
			.holds = "a rigid body reference a drive waits with for the next Havok step, or out of the world until the body has left its Havok world" });

		/**
		 * @brief No Havok step takes the set at the main menu, so there its bodies go once they have left their Havok world. One still in it, as the
		 * player's in a loading screen, keeps its drive for the next step. Main thread, when no step runs, as for ReleaseApplied.
		 */
		void ReleaseDetached()
		{
			std::vector<RE::bhkRigidBody*> detached;
			{
				std::scoped_lock lock(g_setLock);
				std::erase_if(g_set, [&](const Entry& a_entry) {
					if (WorldOf(a_entry.body))
						return false;
					detached.push_back(a_entry.body);
					return true;
				});
				if (detached.empty())
					return;
				g_setIndex.clear();
				for (std::uint32_t i = 0; i < g_set.size(); ++i)
					g_setIndex.emplace(g_set[i].body, i);
			}
			for (auto* body : detached)
				body->DecRefCount();
		}
		[[maybe_unused]] const bool g_outOfWorldDrain = ::Snapshot::Holders::AddOutOfWorldDrain(::Snapshot::Holders::Side::Game, &ReleaseDetached);

		void ApplySet();

		/** @brief The step, bhkWorld vtable slot 0x32: (world, flags), flags 1 for a warm start. */
		struct Step
		{
			static std::uintptr_t thunk(std::uintptr_t a_world, std::uintptr_t a_flags, std::uintptr_t a_c, std::uintptr_t a_d)
			{
				if (t_stepDepth++ != 0) {
					// A nested world, inside the step.
					const auto result = func(a_world, a_flags, a_c, a_d);
					--t_stepDepth;
					return result;
				}
				// A warm start belongs to a load, whose thread the main thread may wait for, so it never waits for the main thread.
				const bool warm = (a_flags & 1) != 0;
				const bool besideMain = !warm && !::FrameAnchors::IsMainThread();
				if (besideMain)
					AcquireStep();
				t_inStep = true;
				ApplySet();
				if (besideMain)
					Lane::StepProperBegins();
				const auto result = func(a_world, a_flags, a_c, a_d);
				t_inStep = false;
				--t_stepDepth;
				if (besideMain) {
					ReleaseStep();
					Lane::StepProperEnds();
				}
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A keyframed body's drive to its node: (body, position[3], rotation[4]). */
		struct Drive
		{
			static void thunk(RE::bhkRigidBody* a_body, const float* a_position, const float* a_rotation)
			{
				if (!t_inStep && a_body && Record(a_body, a_position, a_rotation))
					return;
				func(a_body, a_position, a_rotation);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void ApplySet()
		{
			std::vector<Entry> entries;
			{
				std::scoped_lock lock(g_setLock);
				entries.swap(g_set);
				g_setIndex.clear();
			}
			if (entries.empty())
				return;
			for (auto& entry : entries)
				if (WorldOf(entry.body))
					Drive::func(entry.body, entry.position, entry.rotation);
			std::scoped_lock lock(g_releaseLock);
			for (const auto& entry : entries)
				g_release.push_back(entry.body);
		}

		/** @brief Main thread, when no step runs, since the last reference runs a destructor. */
		void ReleaseApplied()
		{
			std::vector<RE::bhkRigidBody*> bodies;
			{
				std::scoped_lock lock(g_releaseLock);
				bodies.swap(g_release);
			}
			for (auto* body : bodies)
				body->DecRefCount();
		}

		std::atomic<std::uintptr_t> g_drainPending{ 0 };  // the listener whose drain waits for the join

		/** @brief FOCollisionListener's collision damage drain, from the end of the TES cell update. */
		struct DamageDrain
		{
			static void thunk(std::uintptr_t a_listener)
			{
				// It applies collision damage, the player's included, which the main pass reads, so it waits for the join. The array keeps filling until then.
				if (a_listener && !::FrameAnchors::IsMainThread() && Lane::TailOutstanding()) {
					g_drainPending.store(a_listener, std::memory_order_release);
					return;
				}
				func(a_listener);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	namespace
	{
		// The tick's Player3D reads the player's controller and bodies, and its equip queue adds bodies.
		std::optional<WorldHold> g_tickHold;

		constexpr int kMinCpus = 8;

		int ProcessCpus()
		{
			DWORD_PTR processMask = 0, systemMask = 0;
			// 0 for a process with threads in several processor groups, which has more than 64 CPUs.
			(void)::GetProcessAffinityMask(::GetCurrentProcess(), &processMask, &systemMask);
			return processMask ? std::popcount(static_cast<std::uint64_t>(processMask)) : static_cast<int>(::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
		}
	}

	void AtJoin()
	{
		if (const auto listener = g_drainPending.exchange(0, std::memory_order_acq_rel))
			DamageDrain::thunk(listener);
	}

	void Install()
	{
		g_stepTime = reinterpret_cast<float*>(REL::RelocationID(512261, 389089).address());
		g_stepSize = reinterpret_cast<float*>(REL::RelocationID(512263, 389091).address());
		g_carry = reinterpret_cast<float*>(REL::RelocationID(525047, 411517).address());
		g_maxSteps = reinterpret_cast<const std::uint32_t*>(REL::RelocationID(512291, 389139).address());

		bool ok = true;
		const auto detour = [&]<class T>(T*, REL::RelocationID a_id) {
			stl::detour_thunk<T>(a_id);
			ok = ok && T::func.address() != 0;
		};
		detour(static_cast<Step*>(nullptr), REL::RelocationID(76018, 77851));
		detour(static_cast<Drive*>(nullptr), REL::RelocationID(76268, 78100));
		detour(static_cast<DamageDrain*>(nullptr), REL::RelocationID(25298, 25818));
		if (!ok)
			RenderGraph::Fatal("Havok split", "a Havok hook could not be installed");
		// Before the lane's sync point, since the pass's kind is still this pass's there.
		RenderGraph::Engine::MainTick::AddFirst("the Havok split's tick front", [] { g_tickHold.emplace(); });
		RenderGraph::Engine::MainTick::Add("the Havok split's tick end", [] {
			if (Lane::NextPassStepsLane())
				LanePassNext();
			g_tickHold.reset();
		});
		RenderGraph::Engine::MainTick::AddIdle("the Havok input set's release", [] { ReleaseApplied(); });
		g_installed = true;
		logger::info(
			"[Physics] Havok split: keyframed drives go through the input set; an overlapped lane step runs "
			"its Havok step in the tail, started after the next player phase");
	}

	void OnDataLoaded()
	{
		if (!g_installed)
			return;
		const auto setting = [](const char* a_name) -> std::string {
			auto* s = RE::GetINISetting(a_name);
			return s ? std::to_string(s->GetInteger()) : std::string("?");
		};
		logger::info("[Physics] iSimType:HAVOK {}, iNumThreads:HAVOK {}, bUseWorldLock:HAVOK {}", setting("iSimType:HAVOK"), setting("iNumThreads:HAVOK"),
			RE::GetINISetting("bUseWorldLock:HAVOK") ? (RE::GetINISetting("bUseWorldLock:HAVOK")->GetBool() ? "1" : "0") : "?");
		Compat::ImprovedCamera::HoldHavokStep();
		// Precision runs beside the step only through its compat hooks (Compat/Precision.h).
		const bool precision = !Compat::IsLoaded(Compat::Mod::Precision) || Compat::Precision::Install();
		if (!precision)
			logger::warn("[Physics] Precision's compat hooks are not in: every lane step runs inside its pass, which costs frame time");
		// With few CPUs the tail takes them from the main, render and copy group threads, and the main rate falls (by about a quarter at 4 CPUs).
		const int cpus = ProcessCpus();
		if (cpus < kMinCpus)
			logger::info("[Physics] {} CPUs (fewer than {}): every lane step runs inside its pass", cpus, kMinCpus);
		g_tailStep.store(precision && cpus >= kMinCpus, std::memory_order_release);
	}
}
