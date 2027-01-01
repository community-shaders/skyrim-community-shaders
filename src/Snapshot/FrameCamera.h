#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <array>

namespace globals
{
	struct FrameBufferCache;
}

/**
 * @brief The frame camera. The render side makes the engine's per-frame block (VS_PerFrame, b12) from the capture's matrices once per render frame, with
 * its own jitter and the previous camera it last rendered, so a repeated snapshot has no camera motion and a dropped one reprojects from the camera that
 * was really drawn.
 */
namespace Snapshot::FrameCamera
{
	struct Previous
	{
		std::array<float, 16> viewProjUnjittered{};
		RE::NiPoint3 eye{};
	};

	/** @brief Of a row-major 4x4. Zero when singular. */
	std::array<float, 16> Inverse(const std::array<float, 16>& a_m);

	/**
	 * @brief Writes VS_PerFrame's camera rows (c0-c41) as SetCameraData builds them, from row-major matrices. Without a_previous, c16 and c41 are zero, as
	 * for a reflection face. a_out holds 45 float4 rows.
	 */
	void WriteCamera(const std::array<float, 16>& a_view, const std::array<float, 16>& a_proj, const std::array<float, 16>& a_viewProj, const RE::NiPoint3& a_eye,
		std::array<float, 2> a_jitter, const Previous* a_previous, float* a_out);

	/** @brief Game thread, in the capture. */
	void Capture(const RE::NiCamera& a_camera, CameraView& a_view);

	/** @brief Writes the dynamic resolution rows (c43, c44) with ratios of 1: a screen target has the size of what is drawn into it. */
	void WriteFullSizeRatios(float a_clampOffset, float* a_out);

	/** @brief Once the frame's jitter is decided (Main::UpdateJitter), in clip units. This and the accessors below are the render owner's. */
	void BeginRender(std::array<float, 2> a_jitter);

	/** @brief The main view's per-frame block, jittered, for the world passes. */
	const globals::FrameBufferCache& Main();

	/** @brief The same camera unjittered, for the sun query and the post chain. */
	const globals::FrameBufferCache& Post();

	/** @brief What draws from now on is at the display's size. */
	void OnPastUpscale();

	/** @brief Whether the upscaler or PostDisplay has run this render frame. */
	bool PastUpscale();

	/** @brief The camera the frame is drawn with: the snapshot's, placed by the presentation blend and turned by late look. */
	const CameraView& View();

	/** @brief View()'s position, the origin of camera-relative space in every shader. */
	RE::NiPoint3 DrawnEye();

	/**
	 * @brief Where the first-person view is drawn from and its members are placed: the drawn camera's position plus the blended offset of the game's
	 * first-person eye. False outside first person.
	 */
	bool FirstPersonEye(RE::NiPoint3& a_out);

	/**
	 * @brief The heading turn the third-person player's body is drawn with. The camera shows look input's turn stepped while the body's records are
	 * blended, so without this the body would trail by a part of a step that changes with every render.
	 */
	struct BodyTurn
	{
		bool valid = false;
		float yaw = 0.0f;      // radians, positive turns right
		RE::NiPoint3 pivot{};  // late look's, on the turn's vertical axis
	};

	/** @brief Valid in third person while the player's heading follows look input. */
	const BodyTurn& PlayerBodyTurn();

	/** @brief From a per-frame block's matrix, which is stored transposed. */
	std::array<float, 16> RowMajor(const void* a_blockMatrix);

	void StoreTransposed(const std::array<float, 16>& a_m, float* a_out);

	struct Eyes
	{
		RE::NiPoint3 eye{};
		RE::NiPoint3 previous{};
	};
	Eyes EyesOf(const globals::FrameBufferCache& a_block);

	/** @brief A main camera move larger than this (game units) is a jump, which the presentation blend does not blend. */
	inline constexpr float kJumpDistance = 1024.0f;

	std::array<float, 2> Jitter();

	/**
	 * @brief NiCamera::WorldPtToScreenPt3 (AE 70639): x and y in the port, z the depth. False when the point's w is within a_epsilon (the engine's
	 * tolerance is 1e-5). Any thread.
	 */
	bool WorldToScreen(const CameraView& a_view, const RE::NiPoint3& a_point, RE::NiPoint3& a_out, float a_epsilon);

	/** @brief Sets a_view's matrices from its pose, frustum and port, as the capture reads them of a camera. Any thread. */
	void Derive(CameraView& a_view);

	/** @brief Sets worldToCam from the view's rotation, position and frustum, as NiCamera keeps it: rows for x, y, depth and w. Any thread. */
	void UpdateWorldToCam(CameraView& a_view);

	bool WorldToScreen(const float (&a_worldToCam)[4][4], const RE::NiRect<float>& a_port, const RE::NiPoint3& a_point, RE::NiPoint3& a_out, float a_epsilon);
}
