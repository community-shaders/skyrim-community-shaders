#pragma once

#include <string>

namespace Snapshot
{
	struct FrameSnapshot;
}

/**
 * @brief Scaleform on the render graph. CS takes every slot of the engine's GRendererD3D1x but the destructor. It records the calls into
 * the UI stream (UiStream.h), draws the stream's replay at the Interface anchor (Passes.h), and keeps GFx's textures, render targets and
 * video mode itself (UiResources.h). Draws the graph can't take are left out and counted.
 */
namespace RenderGraph::Engine::Scaleform
{
	/** @brief Hooks the renderer's factory and DrawInterface. Must run before the graph initializes. */
	void Install();

	/**
	 * @brief Game thread, before the update's snapshot is published: records the menus' displays into Snapshot::Building()'s UI stream
	 * holder, for ReplaySnapshotUi to draw. Only when RecordsUiOnly.
	 */
	void ProduceUi(RE::UI* a_ui);

	/**
	 * @brief Game thread, a capture point: whether only GFx draws in this DrawInterface, so that it can be recorded and replayed later. True
	 * for an unpaused world frame without the map, a menu's 3D scene or an offscreen PreDisplay. Those draw between the displays, so
	 * other frames replay each display at its EndDisplay to keep the order.
	 */
	bool RecordsUiOnly(const Snapshot::FrameSnapshot& a_snapshot);

	/**
	 * @brief The UI point, render owner: replays a_snapshot's UI stream where Main::DrawFrame calls DrawInterface, for a repeated render
	 * again. a_target is the target the frame left bound. The render thread must name it, since the game thread may be binding targets in
	 * the engine's one shadow state meanwhile. kNONE reads the shadow state, on the game thread.
	 */
	void ReplaySnapshotUi(const Snapshot::FrameSnapshot& a_snapshot, RE::RENDER_TARGET a_target = RE::RENDER_TARGET::kNONE);

	/** @brief Render owner. Whether the map menu's PreDisplay runs now, inside the UI stage. A local map render it makes is the menu's own. */
	bool InMapPreDisplay();

	/** @brief Sets what runs on the render owner at the start of every UI point. a_mapMenu: the map menu is open or draws its map now. */
	void SetOffscreenDraw(void (*a_draw)(bool a_mapMenu));

	/**
	 * @brief Whether the open book's pages are in the memory their targets have now. False from the book's opening until a call copied and
	 * drew every page: the targets have no memory then (MemoryDemand::Use::Book), or hold the last book's pages. Render owner, after DrawInterface's start.
	 */
	bool BookPagesDrawn();

	/**
	 * @brief A menu asks for its 3D scene (UI3DSceneManager::Render), on DrawInterface's thread. False when this DrawInterface only records:
	 * the next update draws the interface inline, with the scene.
	 */
	bool BeginMenuScene();

	/** @brief An ImageSpace effect drew nothing since its texture or its pass is not ready yet: the menu that asked is not complete. Any thread. */
	void NoteEffectHeldBack();

	/** @brief Counts engine render work other than GFx's, which would draw out of order in a record-only DrawInterface. Any thread. */
	void NoteOtherUiWork(const char* a_what);

	/** @brief The UI counts since start as text lines, for the capture's UI trace. Any thread. */
	std::string DescribeCensus();
}
