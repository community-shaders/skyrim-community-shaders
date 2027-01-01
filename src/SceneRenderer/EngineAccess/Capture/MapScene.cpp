#include "MapScene.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"

#include <atomic>

namespace SceneRenderer::MapScene
{
	namespace
	{
		std::atomic<bool> hidesWorld{ false };
		std::array<float, 4> worldRange{};  // main thread

		const float* EngineRange()
		{
			static const REL::Relocation<const float*> range{ REL::Offset(Engine::Address::kHighDetailRange) };
			return range.get();
		}

		// The value moves after the engine's stores, so a capture that reads it has the events of all of them numbered below its own sequence.

		struct EnterMapScene
		{
			static void thunk()
			{
				(void)HighDetailRange();
				func();
				hidesWorld.store(true, std::memory_order_release);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct LeaveMapScene
		{
			// A byte, passed on in the whole register.
			static void thunk(std::uint64_t a_arg)
			{
				func(a_arg);
				hidesWorld.store(false, std::memory_order_release);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		// They chain, so no entry check.
		stl::detour_thunk<EnterMapScene>(REL::RelocationID(52262, 53154));
		HookSites::NoteDetour("the world map hides the world", EnterMapScene::func.address());
		stl::detour_thunk<LeaveMapScene>(REL::RelocationID(52263, 53155));
		HookSites::NoteDetour("the world map shows the world", LeaveMapScene::func.address());
	}

	std::array<float, 4> HighDetailRange()
	{
		const float* range = EngineRange();
		if (range[2] != 0.0f || range[3] != 0.0f)
			worldRange = { range[0], range[1], range[2], range[3] };
		return worldRange;
	}

	bool HidesWorld() { return hidesWorld.load(std::memory_order_acquire); }
}
