#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "Features/DrawcallLimitFix/Core/Scene/Model/Records.h"

namespace DCLF
{
	namespace ShadowCameras
	{
		struct Planes;
	}

	/**
	 * @brief A CPU port of the engine's fade OnVisible for BSFadeNode, BSLeafAnimNode and BSTreeNode (AE 1.6.1170).
	 * It follows the engine instruction for instruction, including MINSS/MAXSS and unordered comparisons,
	 * so the port, FadeStateCS.hlsl and the engine agree to the bit.
	 *
	 * The one value not computed here is the LOD step's distance scale, which uses logf and powf.
	 * The static row carries it from the CPU's CRT as FadeRootStatic::lodScale.
	 */
	namespace FadeState
	{
		/** @brief Update for a frame where the root's bound is in view. Returns kFadeVerdict* bits. */
		std::uint32_t OnVisible(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame);
		/** @brief The animation job's fade update, repeated a_updates times. */
		void AnimatedUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame, std::uint32_t a_updates);

		/**
		 * @brief Render side. The fade update's inputs for this render: the engine's values from the frame ticket
		 * (TicketPart::Fades). The step scales with the game updates the adopted snapshot stands for.
		 * a_camera may be null.
		 */
		FadeFrame SampleFrame(const RE::NiCamera* a_camera);

		/**
		 * @brief Game half (DCLF's frame start, the ticket's parts): the fade update's engine inputs, the main camera's position, LOD
		 * factor and frustum, and the tree height test. Measured from the main camera, so they do not depend on the engine's list
		 * processes running.
		 */
		std::shared_ptr<const void> TakeTicketPart();
		/** @brief Render side. Main camera position and LOD factor (NiCamera +0x184) from the ticket. Zero when no camera was seen. */
		std::array<float, 4> FadeEye();
		/** @brief Render side. Tree height test base and limit from the ticket. The limit is +infinity when off. */
		std::array<float, 2> TreeHeightTest();
		/** @brief Render thread, at the depth commit. */
		void LatchGlobals(float (&a_eye)[4], float (&a_treeHeight)[2]);
		/** @brief Render side. The main camera's frustum planes; false without a camera. The drawn camera's (FrameCamera::View()). */
		bool MainCameraFrustum(ShadowCameras::Planes& a_out);

		/** @brief Game half, while no cull runs: the engine's fade inputs now, with the main camera's eye and LOD factor. */
		FadeFrame FrameNow();
		/**
		 * @brief What the engine's next OnVisible does to a node's fade and faded-in flag: a jump to the target for one last visible
		 * more than a frame ago, one step for a leaf or tree node, whose LOD step stamps the frame first. The engine updates before it
		 * draws, so a seed carries the result and a listing's first render draws the fade the engine would. Returns whether it changed.
		 */
		bool FirstUpdate(FadeNodeState& a_state, const FadeRootStatic& a_root, const float a_centre[3], const FadeFrame& a_frame);

		/**
		 * @brief Any thread of the game half. The LOD metric the engine's cull would leave on a_node (+0x144), from the main camera at the
		 * last frame start. The one on it now before the first.
		 */
		float MetricNow(const RE::NiAVObject& a_node);

		FadeNodeState ReadNode(const RE::NiAVObject& a_node);
		/**
		 * @brief Render thread, while nothing reads the fade nodes. The fade flag bit is set atomically because other writers own the other bits.
		 * Returns whether the fade or the LOD level changed.
		 */
		bool WriteNode(RE::NiAVObject& a_node, const FadeNodeState& a_state);
		/** @brief Size of a node of this plan, for making a copy the engine's functions can run on. */
		std::size_t NodeBytes(std::uint32_t a_plan);
		inline constexpr std::size_t kMaxNodeBytes = 0x1C0;
		/** @brief The plan, chosen by which OnVisible the node's vtable points at. */
		std::uint32_t PlanOf(const RE::NiAVObject& a_node);
		/**
		 * @brief Generation and object are left 0. a_node may be a copy of the node's bytes: only its own bytes are read. a_treeLod is
		 * TreeLodSelected of the live node, which follows a pointer out of the node.
		 */
		FadeRootStatic StaticOf(const RE::NiAVObject& a_node, bool a_treeLod);
		/** @brief Whether a tree's LOD switch selects past child 0. */
		bool TreeLodSelected(const RE::NiAVObject& a_node);
	}
}
