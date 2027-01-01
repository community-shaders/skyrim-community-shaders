// Declarations shared by the Havok world split's files. Internal to src/Simulation.

#pragma once

#include "Simulation/Lane/Physics.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace Simulation::Physics
{
	namespace detail
	{
		extern bool g_installed;
		extern std::atomic<bool> g_tailStep;
		extern float* g_stepTime;
		extern float* g_stepSize;
		extern float* g_carry;
		extern const std::uint32_t* g_maxSteps;
		extern thread_local bool t_inStep;

		struct Entry
		{
			RE::bhkRigidBody* body = nullptr;
			float position[4]{};
			float rotation[4]{};
		};
		extern std::mutex g_setLock;
		extern std::vector<Entry> g_set;
		extern std::unordered_map<RE::bhkRigidBody*, std::uint32_t> g_setIndex;

		RE::hkpWorld* WorldOf(RE::bhkRigidBody* a_body);
		bool Record(RE::bhkRigidBody* a_body, const float* a_position, const float* a_rotation);

		void AcquireStep() noexcept;
		void ReleaseStep() noexcept;
	}
}
