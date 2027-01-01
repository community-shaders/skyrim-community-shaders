
#include "Simulation/Publication.h"

#include "Diagnostics/Capture/Helpers.h"
#include "Utils/Clocks.h"

#include <ORGModuleServices/Async/PublishedValue.h>

#include <atomic>

namespace Simulation::Publication
{
	namespace
	{
		constexpr std::array<const char*, kFamilies> kFamilyNames{ "actors", "objects", "scene" };

		std::array<Hooks, kFamilies> g_hooks{};
		void (*g_beforeCapture)() = nullptr;
		std::atomic<std::uint64_t> g_sealed{ 0 };
		// Main thread.
		std::uint64_t g_version = 0;
		// The sealed step's (Step::time, seconds, sealNs).
		double g_laneTime = 0.0;
		float g_laneSeconds = 0.0f;
		std::int64_t g_sealAt = 0;
		std::shared_ptr<const Step> g_current;
		org::async::PublishedValue<const Step> g_newest;
		std::atomic<std::uint64_t> g_takes{ 0 }, g_made{ 0 }, g_sealNs{ 0 }, g_takeNs{ 0 };

		/** @brief A new step, or g_current when no table changed. */
		std::shared_ptr<const Step> Make(bool a_seal)
		{
			const auto sealed = g_sealed.load(std::memory_order_relaxed);
			auto step = std::make_shared<Step>();
			step->id = sealed;
			step->time = g_laneTime;
			step->seconds = g_laneSeconds;
			step->sealNs = g_sealAt;
			bool changed = !g_current || g_current->id != sealed;
			for (std::size_t f = 0; f < kFamilies; ++f) {
				if (!g_hooks[f].take)
					continue;
				step->tables[f] = g_hooks[f].take(a_seal, sealed);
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
			g_newest.Publish(std::move(a_step));
		}

		std::string StatsLine()
		{
			const auto seals = SealedStep();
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

	void RegisterFamily(Family a_family, const Hooks& a_hooks) { g_hooks[static_cast<std::size_t>(a_family)] = a_hooks; }

	void Seal(float a_game, float a_real)
	{
		const auto start = Util::ClockNs();
		g_laneTime += a_real;
		g_laneSeconds = a_game;
		g_sealAt = start;
		for (std::size_t f = 0; f < kFamilies; ++f)
			if (g_hooks[f].beforeSeal)
				g_hooks[f].beforeSeal();
		g_sealed.fetch_add(1, std::memory_order_release);
		Store(Make(true));
		g_sealNs.fetch_add(Util::ClockNs() - start, std::memory_order_relaxed);
	}

	std::shared_ptr<const Step> Take()
	{
		const auto start = Util::ClockNs();
		g_takes.fetch_add(1, std::memory_order_relaxed);
		Store(Make(false));
		g_takeNs.fetch_add(Util::ClockNs() - start, std::memory_order_relaxed);
		return g_current;
	}

	std::uint64_t SealedStep() noexcept { return g_sealed.load(std::memory_order_acquire); }

	std::shared_ptr<const Step> Newest() { return g_newest.Load(); }

	void SetBeforeCapture(void (*a_callback)()) { g_beforeCapture = a_callback; }

	void CaptureBegins()
	{
		if (g_beforeCapture)
			g_beforeCapture();
	}

	void Install()
	{
		Diagnostics::Capture::RegisterSnapshot("simulation-publication.txt", Diagnostics::Capture::Thread::Game, Diagnostics::Capture::Moment::StartAndEnd,
			[](std::string_view) { return StatsLine(); });
	}
}
