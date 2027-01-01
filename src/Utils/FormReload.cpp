#include "Utils/FormReload.h"

#include "RenderGraph/Native/RenderThread.h"
#include "Utils/GameThread.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace Util::FormReload
{
	namespace
	{
		struct State
		{
			std::vector<Client> clients;        // main thread
			void (*finishFrame)() = nullptr;    // main thread
			std::shared_mutex forms;            // shared: a worker reads forms; exclusive: they are being replaced
			std::atomic<bool> closed{ false };  // the main thread wants `forms`: no worker starts to read
			std::atomic<std::uint32_t> generation{ 0 };
		};

		State& Get()
		{
			// Never destroyed: a worker may still ask while the process ends.
			static State& s_state = *new State;
			return s_state;
		}

		/**
		 * @brief The engine's own release of its references to the actors that moved in the last frame (SE 40408, AE 41422). The reset
		 * calls it only after the forms are gone. An actor whose last reference is there would then ask its freed base for data.
		 */
		void ReleaseMovedActors()
		{
			using func_t = void (*)();
			static REL::Relocation<func_t> func{ REL::RelocationID(40408, 41422) };
			func();
		}

		struct ResetGame
		{
			static void thunk(RE::Main* a_main)
			{
				// Read first: the reset clears the flag at its end.
				if (!a_main->GetRuntimeData().fullReset) {
					func(a_main);
					return;
				}
				logger::info("[FormReload] the game loads its data again: every form is replaced");
				auto& state = Get();
				state.finishFrame();
				// The render side reads forms from its last snapshot. It stays parked until the first update after the reset.
				using namespace RenderGraph::Engine::Native;
				RenderThread::Park();
				// Queued writes hold the forms they write to.
				GameThread::RunQueued();
				{
					// Before the clients drop, so no worker puts back what they let go of.
					state.closed.store(true);
					const std::scoped_lock lock(state.forms);
					for (const auto& client : state.clients)
						if (client.drop)
							client.drop();
					// Letting go can queue writes that put something back.
					GameThread::RunQueued();
					ReleaseMovedActors();
					func(a_main);
					state.generation.fetch_add(1);
					state.closed.store(false);
				}
				for (const auto& client : state.clients)
					if (client.reload)
						client.reload();
				logger::info("[FormReload] the game's data is loaded again");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install(void (*a_finishFrame)())
	{
		Get().finishFrame = a_finishFrame;
		stl::detour_thunk<ResetGame>(REL::RelocationID(35593, 36601));
	}

	void Register(const Client& a_client)
	{
		Get().clients.push_back(a_client);
	}

	std::uint32_t Generation() noexcept
	{
		return Get().generation.load();
	}

	bool HoldsFreedForms(const RE::TESObjectREFR& a_reference)
	{
		constexpr RE::FormID kPlayer = 0x14;
		if (Generation() == 0 || a_reference.GetFormID() != kPlayer)
			return false;
		// Only compared: the race itself may be gone. GetRace would ask the base, which may be gone too.
		const auto* race = static_cast<const RE::PlayerCharacter&>(a_reference).GetActorRuntimeData().race;
		auto* data = RE::TESDataHandler::GetSingleton();  // engine-read: called while a reference is captured, on the game thread
		if (!race || !data)
			return true;
		const auto& races = data->GetFormArray<RE::TESRace>();
		return std::ranges::find(races, race) == races.end();
	}

	Reading::Reading()
	{
		// `closed` first, so new readers can't keep the main thread from the mutex.
		auto& state = Get();
		if (!state.closed.load())
			lock = std::shared_lock(state.forms, std::try_to_lock);
	}
}
