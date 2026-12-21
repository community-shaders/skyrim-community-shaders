// The simulation without the lane: the engine steps everything once in each unpaused Main::Update, and CS takes the step's results
// where the frame's jobs are joined. See Step.h.

#include "Simulation/Step.h"

#include "EnginePorts/MainTick.h"
#include "RenderGraph/Fatal.h"
#include "Utils/FrameTiming.h"

namespace Simulation::detail
{
	namespace
	{
		// Main thread. The step whose jobs StartFrameJobs started, with its frame deltas.
		bool g_stepping = false;
		float g_game = 0.0f, g_real = 0.0f;

		/**
		* @brief JobListManager::StartFrameJobs (SE 34553 / AE 35408), which only Main::Update calls, once and only when the game runs. It
		* has flipped the TexcoordOffset buffer by then. The deltas are the step's here: Main::Update runs the time manager again before
		* it waits for the jobs.
		*/
		struct StartFrameJobs
		{
			static void thunk()
			{
				g_game = *g_delta;
				g_real = *g_realDelta;
				g_stepping = true;
				NoteTextureFlip();
				func();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief After the frame-job wait. A paused update started no jobs and has no step. */
		void AtFrameJobsJoined()
		{
			if (!std::exchange(g_stepping, false))
				return;
			FrameTiming::OnMainPass(true);
			SyncPoint(g_game, g_real);
		}
	}

	bool UpdateStepping() noexcept
	{
		return g_stepping;
	}

	void InstallUpdateStep()
	{
		stl::detour_thunk<StartFrameJobs>(REL::RelocationID(34553, 35408));
		if (!StartFrameJobs::func.address())
			RenderGraph::Fatal("simulation step", "the start of the frame's jobs could not be hooked");
		if (!RenderGraph::Engine::MainTick::AddFirst("the simulation step's sync point", AtFrameJobsJoined))
			RenderGraph::Fatal("simulation step", "the frame-job wait could not be hooked");
		logger::info("[Simulation] without the lane: the engine steps everything once in each update");
	}
}
