#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "Features/DrawcallLimitFix/Features/Fades/FadeUpdate.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Scene/Model/Records.h"

namespace DCLF
{
	/** @brief What the fade update of FadeUpdate.h takes from the engine: the frame's values, and a node's row and state. */
	namespace FadeState
	{
		/** @brief Render side. This render's inputs, from the frame ticket. The step grows with the game updates the snapshot stands for. */
		FadeFrame SampleFrame();

		/** @brief Game half. The ticket's part. It measures from the main camera, so it does not need the engine's list processes to run. */
		std::shared_ptr<const void> TakeTicketPart();
		/** @brief Render side. Main camera position and LOD factor, zero without a camera. */
		std::array<float, 4> FadeEye();
		/** @brief Render side. The tree height test's base and limit, +infinity when off. */
		std::array<float, 2> TreeHeightTest();
		/** @brief Render thread, at the depth commit. */
		void LatchGlobals(float (&a_eye)[4], float (&a_treeHeight)[2]);

		/** @brief Game half, while no cull runs. The inputs as the engine has them now. */
		FadeFrame FrameNow();

		/** @brief Any thread of the game half. The LOD metric the engine's cull would leave on a_node (+0x144), from the camera at the last frame start. */
		float MetricNow(const RE::NiAVObject& a_node);

		/** @brief kFadeRootFade and so on, by the node's class. Its vtable can't tell, since a plugin may have put its own OnVisible there. */
		std::uint32_t PlanOf(const RE::NiAVObject& a_node);
		/** @brief Leaves generation 0. */
		FadeRootStatic StaticOf(const RE::NiAVObject& a_node);
	}
}
