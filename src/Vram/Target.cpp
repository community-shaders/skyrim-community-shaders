#include "Vram/Target.h"

#include "Utils/Switches.h"

#include <algorithm>
#include <atomic>

namespace Vram::Target
{
	namespace
	{
		std::atomic<float> g_percent{ kDefaultPercent };
		std::atomic<std::uint64_t> g_releasing{ 0 };
		std::atomic<std::uint64_t> g_pendingFrees{ 0 };
		std::atomic<bool> g_over{ false };

		std::atomic<std::uint64_t>& TestBudget()
		{
			static std::atomic<std::uint64_t> bytes{ Switches::Number("CS_VRAM_BUDGET_MIB") << 20 };
			return bytes;
		}

		std::uint64_t Share(std::uint64_t a_driverBudget, float a_percent)
		{
			return static_cast<std::uint64_t>(static_cast<double>(Budget(a_driverBudget)) * a_percent / 100.0);
		}
	}

	void SetPercent(float a_percent)
	{
		g_percent.store(std::clamp(a_percent, 0.0f, kHighestPercent), std::memory_order_relaxed);
	}

	float Percent()
	{
		return g_percent.load(std::memory_order_relaxed);
	}

	std::uint64_t Budget(std::uint64_t a_driverBudget)
	{
		const auto test = TestBudget().load(std::memory_order_relaxed);
		return test ? std::min(test, a_driverBudget) : a_driverBudget;
	}

	std::uint64_t Limit(std::uint64_t a_driverBudget)
	{
		return Share(a_driverBudget, Percent());
	}

	std::uint64_t Aim(std::uint64_t a_driverBudget)
	{
		return Share(a_driverBudget, std::max(Percent() - kMarginPercent, 0.0f));
	}

	std::uint64_t Highest(std::uint64_t a_driverBudget)
	{
		return Share(a_driverBudget, kHighestPercent);
	}

	void SetTestBudget(std::uint64_t a_mib)
	{
		TestBudget().store(a_mib << 20, std::memory_order_relaxed);
	}

	void SetReleasing(std::uint64_t a_bytes)
	{
		g_releasing.store(a_bytes, std::memory_order_relaxed);
	}

	std::uint64_t Releasing()
	{
		return g_releasing.load(std::memory_order_relaxed);
	}

	void SetPendingFrees(std::uint64_t a_bytes)
	{
		g_pendingFrees.store(a_bytes, std::memory_order_relaxed);
	}

	std::uint64_t PendingFrees()
	{
		return g_pendingFrees.load(std::memory_order_relaxed);
	}

	bool Follow(std::uint64_t a_usage, std::uint64_t a_driverBudget)
	{
		const bool over = a_driverBudget && a_usage > (Over() ? Aim(a_driverBudget) : Limit(a_driverBudget));
		g_over.store(over, std::memory_order_relaxed);
		return over;
	}

	bool Over()
	{
		return g_over.load(std::memory_order_relaxed);
	}
}
