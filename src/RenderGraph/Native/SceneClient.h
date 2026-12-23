#pragma once

// The scene renderer's part of a native frame. The render graph's native frame calls these at their points; the scene renderer
// (Drawcall Limit Fix) sets them at static initialisation, so they are set before any frame runs.

#include <cstdint>
#include <memory>

namespace Snapshot
{
	struct FrameSnapshot;
}

namespace RenderGraph::Engine::Native
{
	struct SceneClient
	{
		/** @brief The game half starts: before Main::Draw's game half reads the scene. Game thread. */
		void (*gameHalfStart)() = nullptr;
		/** @brief The game half's ticket, which its render half renders. Game thread, after SetupSunAndSky. */
		std::shared_ptr<const void> (*gameTicket)() = nullptr;
		/** @brief The game half ends: the late poses are confirmed with the scene graph as the render half sees it. Game thread. */
		void (*gameHalfEnd)() = nullptr;
		/** @brief Without Light Limit Fix: the update's plain lights, for the point light table. Game thread, after the queued lights and the shadow casters. */
		std::shared_ptr<const void> (*capturePlainLights)(const ::Snapshot::FrameSnapshot& a_snapshot) = nullptr;
		/** @brief The plain lights of the world render that starts, or null. Render thread. */
		void (*adoptPlainLights)(std::shared_ptr<const void> a_lights) = nullptr;
		/** @brief A routed render starts: the frame renders the game half's ticket. Render thread. */
		void (*beginRenderHalf)() = nullptr;
		/** @brief The world's depth draws are done. Render thread. */
		void (*depthPassDrawn)() = nullptr;
		/** @brief The render thread replaced the queued snapshot a_old with a_fresh before rendering it. */
		void (*ticketSuperseded)(const std::shared_ptr<const void>& a_old, const std::shared_ptr<const void>& a_fresh) = nullptr;
		/** @brief The adopted snapshot's ticket, which this frame renders. Render thread. */
		void (*expectTicket)(std::shared_ptr<const void> a_ticket) = nullptr;
	};

	/** @brief The scene renderer's callbacks. */
	inline SceneClient sceneClient;
}
