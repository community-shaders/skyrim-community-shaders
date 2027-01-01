// The overlapped tail's read windows: the main thread opens one where another plugin writes engine state the tail reads, and the tail's writers
// wait while it is open.

#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/LaneInternal.h"

#include "Compat/Compat.h"

#include <array>
#include <atomic>
#include <string>

namespace Simulation::Lane::detail::Tail
{
	std::shared_mutex g_gate;
	thread_local std::uint32_t t_writerDepth = 0;
	thread_local bool t_holdsGate = false;
	void (*g_afterWriter)() = nullptr;

	namespace
	{
		bool g_windowOpen = false;  // main thread

		// Without the windows CBPC's and HDT-SMP's bone writes would race the capture, and IED's and SDS's node writes the tail's world pass.
		const std::array<bool, 3>& NeededWindows()
		{
			static const std::array<bool, 3> needed = [] {
				const bool ied = Compat::IsLoaded(Compat::Mod::ImmersiveEquipmentDisplays), sds = Compat::IsLoaded(Compat::Mod::SimpleDualSheath);
				const std::array<bool, 3> out{ Compat::IsLoaded(Compat::Mod::Cbpc), Compat::IsLoaded(Compat::Mod::HdtSmp), ied || sds };
				std::string list;
				const auto add = [&](bool a_on, std::string_view a_text) {
					if (a_on)
						list += fmt::format("{}{}", list.empty() ? "" : "; ", a_text);
				};
				add(out[0], "CBPC's at Main::Update's entry");
				add(out[1], "HDT-SMP's from the temp effects call to the capture");
				add(out[2], fmt::format("{}'s at Main::Update's epilogue", ied && sds ? "Immersive Equipment Displays' and Simple Dual Sheath" : ied ? "Immersive Equipment Displays" :
																																					   "Simple Dual Sheath"));
				logger::info("[Lane] read windows: {}", list.empty() ? "none" : list);
				return out;
			}();
			return needed;
		}
	}

	/**
	 * @brief Main thread. Waits for the writers in flight, or joins when the next pass steps the lane. Nothing opens while no tail runs, a window is open
	 * or the site's plugin is not loaded.
	 */
	void OpenWindow(WindowSite a_site)
	{
		const auto site = static_cast<std::uint32_t>(a_site);
		if (!g_outstanding.load(std::memory_order_acquire) || !OnMainThread() || g_windowOpen || !NeededWindows()[site])
			return;
		if (!g_gate.try_lock()) {
			// That pass joins before anything else. Writers that queue behind a waiting window block the job threads which the writers in flight need for
			// their own jobs, while a join runs the jobs on this thread too. The temp effects call lies inside a pass, before the next one's delta exists.
			if (a_site != WindowSite::TempEffects && NextPassStepsLane()) {
				Join();
				return;
			}
			g_stats.windowsWaited.fetch_add(1, std::memory_order_relaxed);
			g_gate.lock();
		}
		g_windowOpen = true;
		g_stats.windows.fetch_add(1, std::memory_order_relaxed);
	}

	/** @brief No-op off the main thread or without a window. */
	void CloseWindow()
	{
		if (OnMainThread() && std::exchange(g_windowOpen, false))
			g_gate.unlock();
	}
}
