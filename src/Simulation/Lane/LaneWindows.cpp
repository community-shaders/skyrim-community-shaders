// The overlapped tail's read windows: the main thread opens one where another plugin writes engine state the tail reads, and
// the tail's writers wait while it is open. The gate word, the plugins that need a window, open, close, and the Cell
// animations writer's return to the gate.

#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/LaneInternal.h"

#include "Compat/Compat.h"
#include "Scheduling/EngineTrace.h"
#include "Utils/AtomicStats.h"

#include <atomic>
#include <string>

namespace Simulation::Lane
{
	namespace detail
	{
		namespace Tail
		{
			std::atomic<std::uint32_t> g_gate{ 0 };
			std::atomic<std::uint32_t> g_openSite{ 0 };       // the open window's site (WindowSite), stored before it opens
			thread_local std::uint32_t t_writerDepth = 0;
			thread_local bool t_counted = false;
			// Runs on the writer's thread once its outermost writer span ends, after the read window may open (AfterWriter).
			void (*g_afterWriter)() = nullptr;
		}
	}

	namespace detail::Tail
	{
		namespace
		{
			std::uint32_t g_nextNumber = 0;                   // main thread: the last window's number

			// The plugins' windows, while one is loaded. Without them CBPC's and HDT-SMP's bone writes would race the capture, and IED's and
			// SDS's node writes would race the tail's world pass.
			struct PluginWindows
			{
				bool cbpc = false, smp = false, epilogue = false;
			};
			const PluginWindows& Plugins()
			{
				static const PluginWindows windows = [] {
					PluginWindows out;
					out.cbpc = Compat::IsLoaded(Compat::Mod::Cbpc);
					out.smp = Compat::IsLoaded(Compat::Mod::HdtSmp);
					const bool ied = Compat::IsLoaded(Compat::Mod::ImmersiveEquipmentDisplays), sds = Compat::IsLoaded(Compat::Mod::SimpleDualSheath);
					out.epilogue = ied || sds;
					std::string list;
					const auto add = [&](bool a_on, std::string_view a_text) {
						if (a_on)
							list += fmt::format("{}{}", list.empty() ? "" : "; ", a_text);
					};
					add(out.cbpc, "CBPC's at Main::Update's entry");
					add(out.smp, "HDT-SMP's from the temp effects call to the capture");
					add(out.epilogue, fmt::format("{}'s at Main::Update's epilogue", ied && sds ? "Immersive Equipment Displays' and Simple Dual Sheath" : ied ? "Immersive Equipment Displays" : "Simple Dual Sheath"));
					logger::info("[Lane] read windows: {}", list.empty() ? "none" : list);
					return out;
				}();
				return windows;
			}
		}
	}

	namespace detail
	{
		namespace Tail
		{
			/**
			* @brief Main thread: a plugin's read window opens; it waits for the writers in flight. Nothing opens while no tail runs or the
			* site's plugin is not loaded. Returns the id of the window open on return (this one, or one already open), or 0.
			*/
			std::uint32_t OpenWindow(WindowSite a_site)
			{
				if (!g_outstanding.load(std::memory_order_acquire) || !OnMainThread())
					return 0;
				const auto& plugins = Plugins();
				if (a_site == WindowSite::Entry ? !plugins.cbpc : a_site == WindowSite::TempEffects ? !plugins.smp : !plugins.epilogue)
					return 0;
				auto s = g_gate.load(std::memory_order_acquire);
				if (s & kOpen)
					return s & kIdMask;
				g_nextNumber = (g_nextNumber + kNumberOne) & kNumberMask;
				if (!g_nextNumber)
					g_nextNumber = kNumberOne;
				const std::uint32_t id = kOpen | g_nextNumber;
				const auto site = static_cast<std::uint32_t>(a_site);
				g_openSite.store(site, std::memory_order_relaxed);
				// Only the main thread opens, so the window is still closed here; writers may come and go.
				while (!g_gate.compare_exchange_weak(s, (s & kCountMask) | id, std::memory_order_acq_rel, std::memory_order_acquire)) {}
				s = (s & kCountMask) | id;
				g_stats.windows.fetch_add(1, std::memory_order_relaxed);
				g_stats.siteWindows[site].fetch_add(1, std::memory_order_relaxed);
				if (!(s & kCountMask)) {
					g_reading.store(true, std::memory_order_release);
					return id;
				}
				static_assert(Scheduling::EngineTrace::kReadWindows.size() == static_cast<std::size_t>(WindowSite::Epilogue) + 1);
				const Scheduling::EngineTrace::Scope traced(Scheduling::EngineTrace::Part::ReadWindowWait, nullptr, static_cast<std::uint8_t>(site));
				const auto start = Util::SteadyNowNs();
				g_stats.windowWaits.fetch_add(1, std::memory_order_relaxed);
				g_stats.siteWaits[site].fetch_add(1, std::memory_order_relaxed);
				// The last writer's end notifies while the window is open; a close of this window (CloseWindow) notifies too.
				while ((s & kIdMask) == id && (s & kCountMask)) {
					g_gate.wait(s, std::memory_order_acquire);
					s = g_gate.load(std::memory_order_acquire);
				}
				const auto waited = Util::SteadyNowNs() - start;
				g_stats.windowWaitNs.fetch_add(waited, std::memory_order_relaxed);
				g_stats.siteWaitNs[site].fetch_add(waited, std::memory_order_relaxed);
				Util::AtomicMax(g_stats.windowWaitMaxNs, waited);
				if ((s & kIdMask) != id)
					return 0;
				g_reading.store(true, std::memory_order_release);
				return id;
			}

			/**
			* @brief Any thread: the read window closes (a_id: only that window, 0: any); the waiting writers go on. Counts a breach if a
			* writer is inside.
			*/
			void CloseWindow(std::uint32_t a_id)
			{
				auto s = g_gate.load(std::memory_order_acquire);
				do {
					if (!(s & kOpen) || (a_id && (s & kIdMask) != a_id))
						return;
				} while (!g_gate.compare_exchange_weak(s, s & kCountMask, std::memory_order_acq_rel, std::memory_order_acquire));
				g_reading.store(false, std::memory_order_release);
				if (s & kCountMask)
					g_stats.windowBreaches.fetch_add(1, std::memory_order_relaxed);
				g_gate.notify_all();
			}

			/** @brief Takes a writer span's count back for the Cell animations job after the step proper: waits while a read window is open. */
			void ResumeCellWriter()
			{
				std::uint64_t start = 0;
				for (auto s = g_gate.load(std::memory_order_acquire);;) {
					if (s & kOpen) {
						if (!start) {
							start = Util::SteadyNowNs();
							g_stats.stepResumeWaits.fetch_add(1, std::memory_order_relaxed);
						}
						g_gate.wait(s, std::memory_order_acquire);
						s = g_gate.load(std::memory_order_acquire);
						continue;
					}
					if (g_gate.compare_exchange_weak(s, s + 1, std::memory_order_acq_rel, std::memory_order_acquire))
						break;
				}
				if (start)
					g_stats.stepResumeNs.fetch_add(Util::SteadyNowNs() - start, std::memory_order_relaxed);
			}
		}
	}
}
