#pragma once

// What the native frame calls of the scene renderer (Drawcall Limit Fix), which sets these at static initialisation.

#include <cstdint>
#include <memory>
#include <utility>

namespace Snapshot
{
	struct FrameSnapshot;
}

namespace RenderGraph::Engine::Native
{
	struct SceneClient
	{
		/** @brief Before Main::Draw's game half reads the scene. Game thread. */
		void (*gameHalfStart)() = nullptr;
		/** @brief The ticket that the render half renders. Game thread, after SetupSunAndSky. */
		std::shared_ptr<const void> (*gameTicket)() = nullptr;
		/** @brief The late poses are confirmed with the scene graph as the render half sees it. Game thread. */
		void (*gameHalfEnd)() = nullptr;
		/** @brief Without Light Limit Fix: the update's plain lights. Game thread, after the queued lights and the shadow casters. */
		std::shared_ptr<const void> (*capturePlainLights)(const ::Snapshot::FrameSnapshot& a_snapshot) = nullptr;
		/** @brief The world render's plain lights, or null. Render thread. */
		void (*adoptPlainLights)(std::shared_ptr<const void> a_lights) = nullptr;
		/** @brief Render thread. */
		void (*beginRenderHalf)() = nullptr;
		/** @brief Render thread. */
		void (*depthPassDrawn)() = nullptr;
		/** @brief A newer snapshot replaced a_old's before a render took it. a_fresh is null when it is not a routed update's. */
		void (*ticketSuperseded)(const std::shared_ptr<const void>& a_old, const std::shared_ptr<const void>& a_fresh) = nullptr;
		/** @brief The ticket this frame renders. Render thread. */
		void (*expectTicket)(std::shared_ptr<const void> a_ticket) = nullptr;
		/** @brief Whether the scene renderer's epochs are submitted this frame: not during a load hold. Render thread. */
		bool (*epochsRun)() = nullptr;
		/** @brief Render thread. */
		bool (*drawsShadowViews)() = nullptr;

		/** @brief A callback nobody set, or null. */
		const char* Missing() const
		{
			const std::pair<const char*, bool> callbacks[]{
				{ "gameHalfStart", gameHalfStart != nullptr },
				{ "gameTicket", gameTicket != nullptr },
				{ "gameHalfEnd", gameHalfEnd != nullptr },
				{ "capturePlainLights", capturePlainLights != nullptr },
				{ "adoptPlainLights", adoptPlainLights != nullptr },
				{ "beginRenderHalf", beginRenderHalf != nullptr },
				{ "depthPassDrawn", depthPassDrawn != nullptr },
				{ "ticketSuperseded", ticketSuperseded != nullptr },
				{ "expectTicket", expectTicket != nullptr },
				{ "epochsRun", epochsRun != nullptr },
				{ "drawsShadowViews", drawsShadowViews != nullptr },
			};
			for (const auto& [name, set] : callbacks)
				if (!set)
					return name;
			return nullptr;
		}
	};

	/** @brief RenderThread::InstallHooks stops the game when a callback is missing, so callers don't ask. */
	inline SceneClient sceneClient;
}
