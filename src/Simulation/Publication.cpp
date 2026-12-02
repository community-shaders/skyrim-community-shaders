// The simulation publication: writer families publish, a step is sealed whole, readers take the newest. See Publication.h and
// docs/development/plans/snapsim-design.md.

#include "Simulation/Publication.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Switches.h"
#include "Simulation/Lane.h"
#include "Testing/Testing.h"

#include <atomic>
#include <chrono>

namespace Simulation::Publication
{
	namespace
	{
		constexpr std::array<const char*, kFamilies> kFamilyNames{ "actors", "objects", "scene" };

		struct Settings
		{
			Mode mode = Mode::Off;
			std::array<bool, kFamilies> families{};
		};

		Settings Read()
		{
			Settings settings;
			// Unset is free, the default; off turns the publication off.
			const auto value = Switches::Value("CS_SIM_SNAPSHOT");
			if (value.empty() || value == "free")
				settings.mode = Mode::Free;
			else if (value == "observe")
				settings.mode = Mode::Observe;
			else if (value == "read")
				settings.mode = Mode::Read;
			else if (value != "off")
				logger::warn("[SimPub] CS_SIM_SNAPSHOT={} is not off, observe, read or free; off", value);
			const auto list = Switches::List("CS_SIM_SNAPSHOT_FAMILIES");
			if (list.empty())
				settings.families.fill(true);
			for (const auto& name : list) {
				bool known = false;
				for (std::size_t f = 0; f < kFamilies; ++f)
					if (name == kFamilyNames[f]) {
						settings.families[f] = true;
						known = true;
					}
				if (!known)
					logger::warn("[SimPub] CS_SIM_SNAPSHOT_FAMILIES names {}, which is not actors, objects or scene; ignored", name);
			}
			return settings;
		}

		const Settings& Get()
		{
			static const Settings settings = Read();
			return settings;
		}

		// Cleared at install when the lane cannot seal steps (VR, other runtimes).
		std::atomic<bool> g_usable{ true };

		std::array<Hooks, kFamilies> g_hooks{};
		// Main thread.
		std::uint64_t g_sealed = 0, g_version = 0;
		std::shared_ptr<const Step> g_current;
		std::atomic<std::shared_ptr<const Step>> g_newest;
		std::atomic<std::uint64_t> g_seals{ 0 }, g_takes{ 0 }, g_made{ 0 }, g_sealNs{ 0 }, g_takeNs{ 0 };
		std::chrono::steady_clock::time_point g_lastLine{};

		/** @brief The families' tables for a new step; a_current's pointers when none changed. */
		std::shared_ptr<const Step> Make(bool a_seal)
		{
			auto step = std::make_shared<Step>();
			step->id = g_sealed;
			bool changed = !g_current || g_current->id != g_sealed;
			for (std::size_t f = 0; f < kFamilies; ++f) {
				if (!g_hooks[f].take || !Publishes(static_cast<Family>(f)))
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

	Mode GetMode() noexcept
	{
		return g_usable.load(std::memory_order_relaxed) ? Get().mode : Mode::Off;
	}

	bool Publishes(Family a_family) noexcept
	{
		return GetMode() != Mode::Off && Get().families[static_cast<std::size_t>(a_family)];
	}

	bool Observes(Family a_family) noexcept
	{
		return GetMode() == Mode::Observe && Publishes(a_family);
	}

	bool Reads(Family a_family) noexcept
	{
		const auto mode = GetMode();
		return (mode == Mode::Read || mode == Mode::Free) && Publishes(a_family);
	}

	bool Free() noexcept
	{
		return GetMode() == Mode::Free;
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

	void Seal()
	{
		if (GetMode() == Mode::Off)
			return;
		const auto start = std::chrono::steady_clock::now();
		for (std::size_t f = 0; f < kFamilies; ++f)
			if (g_hooks[f].beforeSeal && Publishes(static_cast<Family>(f)))
				g_hooks[f].beforeSeal();
		++g_sealed;
		Store(Make(true));
		g_seals.fetch_add(1, std::memory_order_relaxed);
		g_sealNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
			std::memory_order_relaxed);
		if (start - g_lastLine >= std::chrono::seconds(10)) {
			g_lastLine = start;
			logger::info("{}", StatsLine());
		}
	}

	std::shared_ptr<const Step> Take()
	{
		if (GetMode() == Mode::Off)
			return nullptr;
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

	void Install()
	{
		const auto& settings = Get();
		if (settings.mode == Mode::Off)
			return;
		// Free drops the locks, so a family on the old path would read without one.
		if (settings.mode == Mode::Free && !std::ranges::all_of(settings.families, [](bool a_on) { return a_on; }))
			RenderGraph::Fatal("simulation snapshot", "CS_SIM_SNAPSHOT=free needs every family in CS_SIM_SNAPSHOT_FAMILIES (actors, objects and scene)");
		if (!Simulation::Lane::Available()) {
			g_usable.store(false, std::memory_order_relaxed);
			logger::warn("[SimPub] the simulation lane is not installed on this runtime, so no step is sealed; CS_SIM_SNAPSHOT is off");
			return;
		}
		std::string families;
		for (std::size_t f = 0; f < kFamilies; ++f)
			if (settings.families[f])
				families += fmt::format("{}{}", families.empty() ? "" : ",", kFamilyNames[f]);
		::Testing::RegisterExitReport([] { logger::info("{}", StatsLine()); });
		logger::info("[SimPub] simulation snapshot: {} for {}", settings.mode == Mode::Observe ? "observe" : settings.mode == Mode::Read ? "read" : "free", families);
	}

	std::string StatsLine()
	{
		const auto seals = g_seals.load(std::memory_order_relaxed);
		const auto takes = g_takes.load(std::memory_order_relaxed);
		std::string out = fmt::format("[SimPub] {} steps sealed (seal {:.1f} us mean), {} takes ({:.1f} us mean), {} steps made", seals,
			seals ? g_sealNs.load(std::memory_order_relaxed) / 1000.0 / seals : 0.0, takes, takes ? g_takeNs.load(std::memory_order_relaxed) / 1000.0 / takes : 0.0,
			g_made.load(std::memory_order_relaxed));
		for (std::size_t f = 0; f < kFamilies; ++f)
			if (g_hooks[f].stats && Publishes(static_cast<Family>(f)))
				out += fmt::format("; {}: {}", kFamilyNames[f], g_hooks[f].stats());
		return out;
	}
}
