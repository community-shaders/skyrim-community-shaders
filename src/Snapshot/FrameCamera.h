#pragma once

#include "Snapshot/FrameSnapshot.h"

#include <array>

namespace globals
{
	struct FrameBufferCache;
}

/**
* @brief The frame camera.
*
* The capture computes each view's camera matrices from the game camera, as BSGraphics::State::SetCameraData does
* (CameraView::view, proj, viewProj, eye). The render side turns the main view into the engine's per-frame block
* (VS_PerFrame, b12) once per render frame: it adds the render-owned jitter and takes the previous camera from what this
* render side last rendered, not from the snapshot. A repeated snapshot so renders with zero camera motion, and a dropped
* one reprojects from the camera that was really drawn.
*
* The graph modes read Main(). Plain D3D11 keeps the engine's own block (globals::game::frameBufferCached): the engine's
* draws read the engine's buffer there, and CS's passes must agree with them.
*/
namespace Snapshot::FrameCamera
{
	/** @brief A previous camera for the per-frame block: its unjittered view-projection (row-major) and its eye. */
	struct Previous
	{
		std::array<float, 16> viewProjUnjittered{};
		RE::NiPoint3 eye{};
	};

	/** @brief Inverse of a row-major 4x4, computed in double. Zero when singular. */
	std::array<float, 16> Inverse(const std::array<float, 16>& a_m);

	/**
	* @brief Writes VS_PerFrame's camera rows (c0-c41) as SetCameraData builds them, from row-major view, unjittered projection and
	* view-projection, and the eye (posAdjust). a_jitter is added to the projection's third row. Without a_previous, c16 and c41
	* are zero, as for a reflection face. a_out holds 45 float4 rows.
	*/
	void WriteCamera(const std::array<float, 16>& a_view, const std::array<float, 16>& a_proj, const std::array<float, 16>& a_viewProj, const RE::NiPoint3& a_eye,
		std::array<float, 2> a_jitter, const Previous* a_previous, float* a_out);

	/** @brief Fills a_view from a camera: placement, frustum, port and SetCameraData's unjittered matrices. Game thread, in the capture. */
	void Capture(const RE::NiCamera& a_camera, CameraView& a_view);

	/** @brief The render frame's dynamic resolution ratios: this frame's and the previous frame's (Upscaling owns them). */
	struct Ratios
	{
		float width = 1.0f, height = 1.0f;
		float previousWidth = 1.0f, previousHeight = 1.0f;
	};

	/** @brief Writes VS_PerFrame's dynamic resolution rows (c43, c44) with fDRClampOffset. */
	void WriteRatios(const Ratios& a_ratios, float a_clampOffset, float* a_out);

	/**
	* @brief Builds the render frame's main camera with its jitter (projection offsets in clip units, State::projectionPosScale's
	* meaning) and dynamic resolution. Once per render frame, when the jitter is decided (Main::UpdateJitter). Render owner.
	*/
	void BeginRender(std::array<float, 2> a_jitter, const Ratios& a_ratios);

	/** @brief Whether the render side builds the frame camera itself, where CS drives the frame. Else the engine's block is read. */
	bool Owned();

	/**
	* @brief The main view's per-frame block for this render frame, jittered: what the world passes draw with. Graph modes: built from
	* the snapshot (BeginRender, or without jitter on a frame that had none). Plain D3D11: the engine's cached block.
	* Render owner.
	*/
	const globals::FrameBufferCache& Main();

	/**
	* @brief The same camera unjittered, as the engine sets it for the sun query and the post chain. Once the frame is back at full
	* resolution (after the upscaler, or Upscaling::PostDisplay) its dynamic resolution ratios are 1. Plain D3D11: the
	* engine's cached block. Render owner.
	*/
	const globals::FrameBufferCache& Post();

	/**
	* @brief The upscaler ran (a_display false) or Upscaling::PostDisplay did (a_display true, which also sets the ratios to 1): the
	* frame is at full resolution for the rest of it. Render owner.
	*/
	void OnFullResolution(bool a_display = false);

	/**
	* @brief The render frame's dynamic resolution ratios for viewports (Renderer::UpdateViewPort's): BeginRender's, or 1 once the
	* frame is at full resolution, or on a frame without BeginRender. Native only. Render owner.
	*/
	std::array<float, 2> ViewportRatios();

	/** @brief The render frame's dynamic resolution as its passes read it: the ratios, and whether the frame draws at full size now. */
	struct Resolution
	{
		Ratios ratios{};
		bool locked = true;  // full size now: before the world, after the upscale, and inside a LockScope
		float Width() const { return locked ? 1.0f : ratios.width; }
		float Height() const { return locked ? 1.0f : ratios.height; }
	};

	/**
	* @brief The render frame's dynamic resolution. Graph modes: the frame's record. BeginRender fixes its ratios, and only CS's render-side
	* hooks move its phase (SetLocked, OnFullResolution, LockScope), so no engine global is read back mid-frame. Plain
	* D3D11: the engine's BSGraphics::State, which the engine owns there. Render owner in native; another thread reads the record as
	* it stands.
	*/
	Resolution DynamicResolution();

	/**
	* @brief The ratios that say how much of a screen target the frame's passes address: DynamicResolution, but ratios of 1 when native
	* mode's world draws at the render size (Frame::Vars::WorldAtRender), where every world target is the render size and every
	* target after the upscale the display size. Shader DR rows, viewports and half-texel offsets read this; render-area maths
	* (Util::ConvertToDynamic) reads DynamicResolution.
	*/
	Resolution Addressing();

	/** @brief Graph modes: whether the upscaler or PostDisplay has set the render frame back to full resolution. Plain D3D11: true. */
	bool FullResolution();

	/** @brief Graph modes: the world from here on draws at the frame's ratios (false) or at full size (true). Render owner. Else nothing. */
	void SetLocked(bool a_locked);

	/** @brief Graph modes: the frame draws at full size for the scope's life, then as it drew before. Render owner. Else nothing. */
	class LockScope
	{
	public:
		LockScope();
		~LockScope();
		LockScope(const LockScope&) = delete;
		LockScope& operator=(const LockScope&) = delete;

	private:
		bool previous = true;
	};

	/**
	* @brief The render frame's main camera as a view: the adopted snapshot's, turned by late look in native (Camera Latency Fix). What
	* the frame is drawn with, for render-side readers that cull or place by the camera (frustum planes, view direction). Its position
	* is where the camera is, and native's per-frame block takes it as CameraPosAdjust (the eye), so it can differ from the snapshot's
	* camera position by the presentation blend and a late look orbit.
	* Plain D3D11: the adopted snapshot's camera. Render owner.
	*/
	const CameraView& View();

	/**
	* @brief The eye the render frame draws from: the per-frame block's CameraPosAdjust, the origin of camera-relative space in every
	* shader. Use it for anything a render makes camera-relative (positions, grids keyed by the eye's cell, heights against the eye).
	* Graph modes: the drawn camera's position (View()), which the presentation blend and late look move off the snapshot's game camera.
	* Plain D3D11: the engine's eye. Render owner.
	*/
	RE::NiPoint3 DrawnEye();

	/**
	* @brief The render frame's first-person eye, where the first-person view is drawn from and its members are placed: the drawn camera's
	* position plus the first-person eye's offset from the game camera (CameraSample::firstPersonEye), that offset blended on the main
	* clock like the camera. The members' place relative to it is their animation alone, so the view and the members never part.
	* False outside first person or without the eye. Graph modes, render owner, after the frame's camera is taken.
	*/
	bool FirstPersonEye(RE::NiPoint3& a_out);

	/**
	* @brief Test hook (cs-test "campin"): while pinned, every render frame draws from the camera the first pinned frame drew, whatever
	* the game camera does. Frames that still change while the game camera moves depend on it: a reader of the game's camera where the
	* drawn one belongs. Native only; any thread.
	*/
	void Pin(bool a_pinned);

	/**
	* @brief The heading turn the render frame draws the third-person player's body with, so the body keeps its blended angle to the
	* drawn camera. In third person the look input turns the player and the camera together. The camera shows that turn stepped: the
	* newest snapshot's, plus late look's input the snapshot does not hold yet. The body's records are blended to the presentation
	* time, so without this turn the body would trail the camera by a part of a step that changes with every render.
	*/
	struct BodyTurn
	{
		bool valid = false;
		float yaw = 0.0f;      // radians, positive turns right, as the camera's heading
		RE::NiPoint3 pivot{};  // the turn's vertical axis passes through it: the pivot late look orbits the camera around
	};

	/**
	* @brief The render frame's body turn: the drawn camera's heading less the heading the presentation blend gives the camera's
	* samples. Valid in native third person while the player's heading follows look input (not free rotation, not mounted). Render
	* owner, after the frame's camera is taken.
	*/
	const BodyTurn& PlayerBodyTurn();

	/** @brief A per-frame block matrix (stored transposed) as the engine's row-major camera data holds it. */
	std::array<float, 16> RowMajor(const void* a_blockMatrix);

	/** @brief Stores a row-major 4x4 transposed, as per-frame blocks hold matrices (RowMajor's inverse). a_out holds 16 floats. */
	void StoreTransposed(const std::array<float, 16>& a_m, float* a_out);

	/** @brief A per-frame block's eye (CameraPosAdjust) and previous eye (CameraPreviousPosAdjust). */
	struct Eyes
	{
		RE::NiPoint3 eye{};
		RE::NiPoint3 previous{};
	};
	Eyes EyesOf(const globals::FrameBufferCache& a_block);

	/**
	* @brief A main camera move larger than this between two of its values is a jump (game units): a teleport the snapshot flags, or
	* a pair the presentation blend does not blend.
	*/
	inline constexpr float kJumpDistance = 1024.0f;

	/** @brief The render frame's jitter as BeginRender got it. Render owner. */
	std::array<float, 2> Jitter();

	/**
	* @brief NiCamera::WorldPtToScreenPt3 (AE 0x140d2c5b0) with a_view's worldToCam and port: a_out's x and y in the port, z the depth.
	* False, a_out untouched, when the point's w is within a_epsilon (the engine's tolerance is 1e-5). Any thread.
	*/
	bool WorldToScreen(const CameraView& a_view, const RE::NiPoint3& a_point, RE::NiPoint3& a_out, float a_epsilon);

	/**
	* @brief Sets a_view's worldToCam from its rotation, position and frustum, as NiCamera keeps it: rows for the port's x and y, the
	* depth (0 at near, 1 at far) and w, each with its translation. A placed or turned camera needs it, since the captured matrix is the
	* game camera's. Any thread.
	*/
	void UpdateWorldToCam(CameraView& a_view);

	/** @brief WorldToScreen with a camera's worldToCam and port as the engine holds them (NiCamera's, a shadow camera's). Any thread. */
	bool WorldToScreen(const float (&a_worldToCam)[4][4], const RE::NiRect<float>& a_port, const RE::NiPoint3& a_point, RE::NiPoint3& a_out, float a_epsilon);
}
