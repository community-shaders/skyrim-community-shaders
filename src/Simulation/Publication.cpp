// The simulation publication: writer families publish, a step is sealed whole, readers take the newest. See Publication.h.

#include "Simulation/Publication.h"

#include "Simulation/PublicationTimes.h"
#include "Testing/Testing.h"

#include <atomic>
#include <chrono>

namespace Simulation::Publication
{
	namespace
	{
		constexpr std::array<const char*, kFamilies> kFamilyNames{ "actors", "objects", "scene" };

		std::array<Hooks, kFamilies> g_hooks{};
		void (*g_beforeCapture)() = nullptr;
		// Main thread.
		std::uint64_t g_sealed = 0, g_version = 0;
		// The sealed lane step's times (Step::time, seconds, sealNs).
		double g_laneTime = 0.0;
		float g_laneSeconds = 0.0f;
		std::int64_t g_sealAt = 0;
		std::shared_ptr<const Step> g_current;
		std::atomic<std::shared_ptr<const Step>> g_newest;
		std::atomic<std::uint64_t> g_seals{ 0 }, g_takes{ 0 }, g_made{ 0 }, g_sealNs{ 0 }, g_takeNs{ 0 };
		std::chrono::steady_clock::time_point g_lastLine{};

		/** @brief The families' tables for a new step; a_current's pointers when none changed. */
		std::shared_ptr<const Step> Make(bool a_seal)
		{
			auto step = std::make_shared<Step>();
			step->id = g_sealed;
			step->time = g_laneTime;
			step->seconds = g_laneSeconds;
			step->sealNs = g_sealAt;
			bool changed = !g_current || g_current->id != g_sealed;
			for (std::size_t f = 0; f < kFamilies; ++f) {
				if (!g_hooks[f].take)
					continue;
				step->tables[f] = g_hooks[f].take(a_seal, g_sealed);
				changed = changed || !g_current || g_current->tables[f] != step->tables[f];
			}
			if (!changed)
				return g_current;
			step->version = ++g_version;
			g_made.fetch_add(1, std::memory_order_relaxed);
			return step;
		}

		void Store(std::shared_ptr<const Step> a_step)
		{
			if (a_step == g_current)
				return;
			g_current = a_step;
			g_newest.store(std::move(a_step), std::memory_order_release);
		}
	}

	const char* Name(Family a_family) noexcept
	{
		const auto f = static_cast<std::size_t>(a_family);
		return f < kFamilies ? kFamilyNames[f] : "?";
	}

	void RegisterFamily(Family a_family, const Hooks& a_hooks)
	{
		g_hooks[static_cast<std::size_t>(a_family)] = a_hooks;
	}

	void Seal(float a_game, float a_real)
	{
		const auto start = std::chrono::steady_clock::now();
		g_laneTime += a_real;
		g_laneSeconds = a_game;
		g_sealAt = std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
		for (std::size_t f = 0; f < kFamilies; ++f)
			if (g_hooks[f].beforeSeal)
				g_hooks[f].beforeSeal();
		++g_sealed;
		Store(Make(true));
		g_seals.fetch_add(1, std::memory_order_relaxed);
		const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
		g_sealNs.fetch_add(ns, std::memory_order_relaxed);
		Times::Sealed(ns);
		if (start - g_lastLine >= std::chrono::seconds(10)) {
			g_lastLine = start;
			logger::info("{}", StatsLine());
		}
	}

	std::shared_ptr<const Step> Take()
	{
		const auto start = std::chrono::steady_clock::now();
		g_takes.fetch_add(1, std::memory_order_relaxed);
		Store(Make(false));
		g_takeNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
			std::memory_order_relaxed);
		return g_current;
	}

	std::shared_ptr<const Step> Newest()
	{
		return g_newest.load(std::memory_order_acquire);
	}

	std::uint64_t SealedSteps() noexcept
	{
		return g_sealed;
	}

	void SetBeforeCapture(void (*a_callback)())
	{
		g_beforeCapture = a_callback;
	}

	void CaptureBegins()
	{
		if (g_beforeCapture)
			g_beforeCapture();
	}

	void Install()
	{
		Times::Install();
		::Testing::RegisterExitReport([] { logger::info("{}", StatsLine()); });
	}

	std::string StatsLine()
	{
		const auto seals = g_seals.load(std::memory_order_relaxed);
		const auto takes = g_takes.load(std::memory_order_relaxed);
		std::string out = fmt::format("[SimPub] {} steps sealed (seal {:.1f} us mean), {} takes ({:.1f} us mean), {} steps made", seals,
			seals ? g_sealNs.load(std::memory_order_relaxed) / 1000.0 / seals : 0.0, takes, takes ? g_takeNs.load(std::memory_order_relaxed) / 1000.0 / takes : 0.0,
			g_made.load(std::memory_order_relaxed));
		for (std::size_t f = 0; f < kFamilies; ++f)
			if (g_hooks[f].stats)
				out += fmt::format("; {}: {}", kFamilyNames[f], g_hooks[f].stats());
		return out;
	}
}
