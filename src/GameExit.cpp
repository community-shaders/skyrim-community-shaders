#include "GameExit.h"

#include "Diagnostics/Sections/Recovery.h"
#include "Globals.h"
#include "HangWatchdog.h"
#include "NativeMenu/NativeMenu.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderThread.h"
#include "ShaderCache.h"
#include "Simulation/Lane/Lane.h"
#include "Utils/FileLane.h"

#include <cstdlib>
#include <mutex>
#include <vector>

namespace GameExit
{
	namespace
	{
		namespace RenderThread = RenderGraph::Engine::Native::RenderThread;

		struct Handlers
		{
			std::mutex mutex;
			std::vector<void (*)()> list;
		};

		Handlers& GetHandlers()
		{
			static auto* handlers = new Handlers;  // never destroyed: static destructors run beside the process's end
			return *handlers;
		}

		/**
		 * @brief Waits until the engine's save thread has written every queued save, as the save manager's destructor does: the thread empties
		 * its queue before it looks at the flag. No time limit, since a save that is cut short is lost.
		 */
		void FinishEngineSaves()
		{
			auto* manager = RE::BGSSaveLoadManager::GetSingleton();
			if (!manager)
				return;
			auto& thread = manager->GetRuntimeData().thread;
			if (!thread.thread)
				return;
			auto& state = thread.GetThreadRuntimeData();
			std::atomic_ref(state.isRunnning).store(false, std::memory_order_release);
			::SetEvent(state.haveTask.event);
			// The hang watchdog is off by now, so this line is all that shows where a game that never ends stands.
			logger::info("[Exit] waiting for the engine's saves");
			::WaitForSingleObject(thread.thread, INFINITE);
		}

		void WriteEnginePreferences()
		{
			auto* preferences = RE::INIPrefSettingCollection::GetSingleton();
			if (!preferences || !preferences->OpenHandle(true))
				return;
			preferences->WriteAllSettings();
			preferences->CloseHandle();
		}

		struct EngineShutdown
		{
			static void thunk()
			{
				Diagnostics::Sections::Recovery::Closing();
				// A long save is no hang.
				HangWatchdog::Ignore();
				// The simulation lane's last step still writes the scene, which a queued save reads.
				Simulation::Lane::JoinTail();
				FinishEngineSaves();
				WriteEnginePreferences();
				RenderThread::StopForClose([] {
					NativeMenu::FinishSaves();
					Util::FileLane::FinishSaves();
					logger::info("[Exit] the game's saves and settings are written; the process ends before the engine's shutdown");
					auto& handlers = GetHandlers();
					{
						const std::scoped_lock lock(handlers.mutex);
						for (auto handler = handlers.list.rbegin(); handler != handlers.list.rend(); ++handler)
							(*handler)();
					}
					spdlog::apply_all([](const std::shared_ptr<spdlog::logger>& a_logger) { a_logger->flush(); });
					::TerminateProcess(::GetCurrentProcess(), EXIT_SUCCESS);
				});
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		stl::detour_thunk<EngineShutdown>(REL::RelocationID(35552, 36551));
		if (!EngineShutdown::func.address())
			RenderGraph::Fatal("game exit", "Engine::Shutdown could not be hooked, so the engine would free what other threads still use");
	}

	void OnExit(void (*a_handler)())
	{
		auto& handlers = GetHandlers();
		{
			const std::scoped_lock lock(handlers.mutex);
			handlers.list.push_back(a_handler);
		}
		std::atexit(a_handler);
	}

	void WindowCloses()
	{
		globals::game::quitGame = true;  // engine-read: CS's own flag
		Diagnostics::Sections::Recovery::Closing();
		RenderThread::StopForClose([] {
			NativeMenu::FinishSaves();
			Util::FileLane::FinishSaves();
			RenderGraph::Engine::Native::Shutdown();
		});
		if (globals::shaderCache)
			globals::shaderCache->StopCompilation();
	}

	void WindowsEnds() { Diagnostics::Sections::Recovery::Closing(); }

	void LoopEnds()
	{
		Diagnostics::Sections::Recovery::Closing();
		RenderThread::StopForClose([] {
			NativeMenu::FinishSaves();
			Util::FileLane::FinishSaves();
		});
	}
}
