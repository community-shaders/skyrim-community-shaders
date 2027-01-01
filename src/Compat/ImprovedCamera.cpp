#include "Compat/ImprovedCamera.h"

#include "Compat/Compat.h"
#include "EnginePorts/MainTick.h"
#include "Simulation/Lane/Physics.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "Utils/Modules.h"

namespace Compat::ImprovedCamera
{
	namespace
	{
		// The plugin looks at the controller at each camera update, so it remembers one of the newest few at most.
		constexpr std::size_t kKept = 4;
		// Never destroyed: the game's physics are gone when CS is unloaded.
		auto& g_kept = *new std::array<RE::NiPointer<RE::bhkCharacterController>, kKept>;  // holder: ImprovedCamera.Controllers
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

		/**
		* @brief The mod chooses the world camera's near distance inside its detour of NiCamera's set-perspective function (SE 69273, AE 70643).
		* The engine calls that several times a frame around its depth shift (SE 100408, AE 107126), which CS replaces. Without a call the
		* distance stays what it was, and what is close to the eye on a horse or at a forge is cut away. So this makes the depth shift's last
		* call, with its arguments. Main thread, at an update's end: the next update's capture reads the frustum.
		*/
		void PlaceNearDistance(const Snapshot::FrameSnapshot& a_snapshot)
		{
			if (a_snapshot.kind != Snapshot::FrameKind::World)
				return;
			static REL::Relocation<std::byte**> worldSceneGraph{ REL::RelocationID(528087, 415032) };
			auto* camera = RE::Main::WorldRootCamera();  // engine-read: main thread, to write its frustum
			auto* graph = *worldSceneGraph;
			if (!camera || !graph)
				return;
			// SceneGraph::GetFarDistance and GetNearDistance (vtable +0x1F0 and +0x1F8), and the FOV it was last given (+0x13C).
			using Distance = float (*)(const void*);
			const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(graph);
			const float farDistance = reinterpret_cast<Distance>(vtable[0x1F0 / 8])(graph);
			const float nearDistance = reinterpret_cast<Distance>(vtable[0x1F8 / 8])(graph);
			const float fov = *reinterpret_cast<const float*>(graph + 0x13C);
			static REL::Relocation<std::uint32_t*> width{ REL::RelocationID(525002, 411483) };
			static REL::Relocation<std::uint32_t*> height{ REL::RelocationID(525003, 411484) };
			static REL::Relocation<float*> lodFov{ REL::RelocationID(263772, 470051) };
			using SetPerspective = void (*)(RE::NiCamera*, float, float, float, std::uint32_t, std::uint32_t, bool, bool, float);
			static REL::Relocation<SetPerspective> setPerspective{ REL::RelocationID(69273, 70643) };
			setPerspective(camera, fov, nearDistance, farDistance, *width, *height, false, false, *lodFov);
		}

		/** @brief HUDMenu::PostDisplay (vtable slot 6), around the mod's hook there. */
		struct PostDisplay
		{
			static void thunk(RE::IMenu* a_menu)
			{
				const Simulation::Physics::WorldHold world;
				func(a_menu);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		[[maybe_unused]] const bool g_holder = Snapshot::Holders::Register({ .name = "ImprovedCamera.Controllers", .bound = Snapshot::Holders::Bound::Process, .side = Snapshot::Holders::Side::Game, .count = [] { return Snapshot::Holders::Count{ .items = static_cast<std::uint64_t>(std::ranges::count_if(g_kept, [](const auto& a_kept) { return a_kept != nullptr; })) }; }, .limit = "at most 4", .maxItems = kKept, .varies = "how many controllers the player has had", .holds = "one of the player's newest character controllers" });
	}

	void Install()
	{
		if (!IsLoaded(Mod::ImprovedCamera))
			return;
		Snapshot::RegisterUpdateEnd(&PlaceNearDistance);
		if (!::RenderGraph::Engine::MainTick::AddIdle("Improved Camera's character controllers", &KeepPlayerController)) {
			logger::warn("[Compat] Improved Camera: the main tick is not hooked, so the player may lose the mod's collision bumpers at a load");
			return;
		}
		logger::info("[Compat] Improved Camera: the player's last {} character controllers stay referenced, so it sees each new one", kKept);
	}

	void HoldHavokStep()
	{
		if (!IsLoaded(Mod::ImprovedCamera))
			return;
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_HUDMenu[0] };
		const auto slot = *reinterpret_cast<const std::uintptr_t*>(vtbl.address() + 6 * sizeof(void*));
		if (Util::ModuleAt(slot) != ::GetModuleHandleW(Dll(Mod::ImprovedCamera).data())) {
			logger::warn("[Compat] Improved Camera: HUDMenu::PostDisplay ({:#x}) is not its hook, so a Havok step can run beside its collision bumpers", slot);
			return;
		}
		PostDisplay::func = vtbl.write_vfunc(6, PostDisplay::thunk);
		logger::info("[Compat] Improved Camera: its HUDMenu::PostDisplay hook waits while a Havok step runs");
	}
}
