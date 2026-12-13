#include "Compat/ImprovedCamera.h"

#include "Compat/Compat.h"
#include "RenderGraph/Engine/MainTick.h"

namespace Compat::ImprovedCamera
{
	namespace
	{
		// The plugin looks at the controller at each camera update, so it remembers one of the newest few at most.
		constexpr std::size_t kKept = 4;
		std::array<RE::NiPointer<RE::bhkCharacterController>, kKept> g_kept;
		std::size_t g_next = 0;
		const RE::bhkCharacterController* g_newest = nullptr;

		// Main thread, with no frame job beside it, so an older controller's last release here is safe. The engine took it out of the
		// Havok world before it let it go.
		void KeepPlayerController()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* controller = player ? player->GetCharController() : nullptr;
			if (!controller || controller == g_newest)
				return;
			g_newest = controller;
			g_kept[g_next].reset(controller);
			g_next = (g_next + 1) % kKept;
		}
	}

	void Install()
	{
		if (!IsLoaded(Mod::ImprovedCamera))
			return;
		if (!::RenderGraph::Engine::MainTick::AddIdle("Improved Camera's character controllers", &KeepPlayerController)) {
			logger::warn("[Compat] Improved Camera: the main tick is not hooked, so the player may lose the mod's collision bumpers at a load");
			return;
		}
		logger::info("[Compat] Improved Camera: the player's last {} character controllers stay referenced, so it sees each new one", kKept);
	}
}
