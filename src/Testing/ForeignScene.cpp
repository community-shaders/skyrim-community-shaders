// The test command "foreignscene": a local map scene submitted on the game thread. See ForeignScene.h.
#include "Testing/ForeignScene.h"

#if !defined(CS_RELEASE_PROFILE)

#	include <RE/B/BSCullingJob.h>
#	include <RE/B/BSShaderAccumulator.h>
#	include <RE/H/HUDMenu.h>
#	include <RE/L/LoadedAreaBound.h>
#	include <RE/L/LocalMapMenu.h>
#	include <RE/M/MenuControls.h>

#	include <array>
#	include <cstdlib>

namespace Testing::ForeignScene
{
	namespace
	{
		// LocalMapMenu's largest size over the runtimes. Its constructor fills all of it.
		constexpr std::size_t kLocalMapMenuSize = 0x30480;
		constexpr std::size_t kPreDisplaySlot = 7;
		// A cell's node children with objects. The land (2) keeps its render passes until the engine clears them once a frame.
		constexpr std::array<std::uint16_t, 3> kCellChildren{ 3, 6, 7 };

		struct State
		{
			std::uint32_t left = 0;
			std::uint64_t scenes = 0;
			bool hooked = false;
			RE::LocalMapMenu* map = nullptr;
			void (*hudDisplay)() = nullptr;
		} g_state;

		RE::LocalMapMenu* MakeLocalMap()
		{
			auto* memory = std::calloc(1, kLocalMapMenuSize);
			if (!memory)
				return nullptr;
			static REL::Relocation<RE::LocalMapMenu* (*)(void*)> construct{ RELOCATION_ID(52076, 52964) };
			auto* map = construct(memory);
			// The map takes no input: the constructor registers its handler.
			RE::MenuControls::GetSingleton()->RemoveHandler(map->GetRuntimeData().unk303F0.get());
			map->localCullingProcess.GetLocalMapCamera()->currentState->Begin();
			return map;
		}

		void PlaceCamera(RE::LocalMapCamera& a_camera)
		{
			// The camera looks down from the area's top to its bottom. Which of the two corners is the higher one differs from their names.
			if (const auto& bound = RE::TES::GetSingleton()->GetRuntimeData2().loadedAreaBound) {
				const auto &a = bound->boundsMin, &b = bound->boundsMax;
				RE::NiPoint3 top{ std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z) }, bottom{ std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z) };
				a_camera.SetAreaBounds(top, bottom);
			}
			// Two cells wide, in the shape of the map's target.
			a_camera.SetDefaultStateMinFrustumDimensions(8192.0f, 4608.0f);
			auto position = RE::PlayerCharacter::GetSingleton()->GetPosition();
			a_camera.SetDefaultStateInitialPosition(position);
			a_camera.defaultState->translation = {};
			a_camera.Update();
		}

		void CullCell(RE::BSCullingJob& a_job, const RE::TESObjectCELL* a_cell)
		{
			auto* loaded = a_cell && a_cell->IsAttached() ? a_cell->GetRuntimeData().loadedData : nullptr;
			if (!loaded || !loaded->cell3D)
				return;
			static REL::Relocation<void (*)(RE::BSCullingJob*, std::int32_t, std::uint32_t)> cull{ RELOCATION_ID(100213, 106921) };
			auto& children = loaded->cell3D->GetChildren();
			for (const auto index : kCellChildren) {
				if (index >= children.size() || !children[index])
					continue;
				a_job.scene = children[index];
				cull(&a_job, 0, 0);
			}
			a_job.scene = nullptr;
		}

		void Render()
		{
			using Mode = RE::BSGraphics::SetRenderTargetMode;
			auto* tes = RE::TES::GetSingleton();
			auto* sceneNode = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			if (!tes || !sceneNode)
				return;
			auto* map = PlacedLocalMap();
			if (!map)
				return;
			auto& process = map->localCullingProcess;
			auto& camera = *process.GetLocalMapCamera();
			auto* data = process.GetRendererData();
			if (!data || !data->accumulator || !camera.camera)
				return;

			// The engine's local map mode: the properties make their local map passes.
			static REL::Relocation<bool*> localMapMode{ RELOCATION_ID(527793, 414746) };
			static REL::Relocation<void (*)(void*, std::uint32_t, std::uint32_t, Mode, bool)> setTarget{ RELOCATION_ID(75646, 77453) };
			static REL::Relocation<void (*)(void*, std::int32_t, Mode, std::int32_t, bool)> setDepth{ RELOCATION_ID(75647, 77454) };
			static REL::Relocation<void (*)(RE::NiCamera*, RE::BSShaderAccumulator*, std::uint32_t)> submit{ RELOCATION_ID(99789, 106436) };
			static REL::Relocation<void (*)(RE::BSShaderAccumulator*, bool)> clearPasses{ RELOCATION_ID(99964, 106610) };

			auto* accumulator = data->accumulator.get();
			accumulator->GetRuntimeData().activeShadowSceneNode = sceneNode;
			const bool mode = std::exchange(*localMapMode.get(), true);
			auto& job = process.cullingJob;
			job.camera = camera.camera;
			if (tes->interiorCell)
				CullCell(job, tes->interiorCell);
			else if (tes->gridCells)
				for (std::uint32_t x = 0; x < tes->gridCells->length; ++x)
					for (std::uint32_t y = 0; y < tes->gridCells->length; ++y)
						CullCell(job, tes->gridCells->GetCell(x, y));

			auto* targets = RE::BSGraphics::RenderTargetManager::GetSingleton();
			setDepth(targets, RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN, Mode::SRTM_CLEAR, 0, false);
			setTarget(targets, 0, RE::RENDER_TARGET::kLOCAL_MAP_SWAP, Mode::SRTM_CLEAR, true);
			submit(camera.camera.get(), accumulator, 0);
			setDepth(targets, -1, Mode::SRTM_RESTORE, 0, false);

			*localMapMode.get() = mode;
			clearPasses(accumulator, false);
			++g_state.scenes;
		}

		struct PreDisplay
		{
			static void thunk(RE::HUDMenu* a_menu)
			{
				if (g_state.left) {
					--g_state.left;
					Render();
				}
				if (g_state.hudDisplay)
					g_state.hudDisplay();
				func(a_menu);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void Hook()
		{
			if (std::exchange(g_state.hooked, true))
				return;
			REL::Relocation<std::uintptr_t> table{ RE::VTABLE_HUDMenu[0] };
			PreDisplay::func = table.write_vfunc(kPreDisplaySlot, PreDisplay::thunk);
		}
	}

	RE::LocalMapMenu* PlacedLocalMap()
	{
		if (!g_state.map)
			g_state.map = MakeLocalMap();
		if (g_state.map)
			PlaceCamera(*g_state.map->localCullingProcess.GetLocalMapCamera());
		return g_state.map;
	}

	void SetHudDisplay(void (*a_call)())
	{
		Hook();
		g_state.hudDisplay = a_call;
	}

	void Start(std::uint32_t a_displays)
	{
		Hook();
		g_state.left = a_displays;
		logger::info("[TEST] foreignscene: rendering for {} HUD displays", a_displays);
	}

	void OnGameUpdate()
	{
		if (!g_state.left && !g_state.hudDisplay)
			return;
		if (auto* ui = RE::UI::GetSingleton())
			if (auto hud = ui->GetMenu(RE::HUDMenu::MENU_NAME))
				hud->menuFlags.set(RE::UI_MENU_FLAGS::kRendersOffscreenTargets);
	}

	bool Check(std::string& a_error)
	{
		logger::info("[TEST] foreignscene: {} scenes rendered", g_state.scenes);
		if (!g_state.scenes) {
			a_error = "foreignscene rendered nothing";
			return false;
		}
		return true;
	}
}

#else

namespace Testing::ForeignScene
{
	void Start(std::uint32_t) {}
	void OnGameUpdate() {}
	void SetHudDisplay(void (*)()) {}
	RE::LocalMapMenu* PlacedLocalMap() { return nullptr; }
	bool Check(std::string&) { return true; }
}

#endif
