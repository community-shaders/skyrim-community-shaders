#pragma once

#include "Snapshot/FrameCamera.h"

#include <array>

/**
 * @brief Guest and D3D11 only: the upscaler's render area, expressed through the engine's dynamic resolution.
 *
 * In those modes the world draws into the top-left render-size part of display-sized engine targets. The engine's viewports and
 * VS_PerFrame's c43/c44 rows take that part from BSGraphics::State's dynamic resolution ratios, so CS writes the upscaler's
 * render/display ratio there every frame and moves the "lock" through the frame: full size before the world, the render area
 * during it, full size again after the upscale.
 *
 * This is the only code that writes those engine fields, and the only place the frame's ratios are read. Native draws the world
 * into render-sized targets, never writes the engine's ratios, and addresses every target whole (ratios of 1).
 *
 * The ratio is not dynamic: it changes only with the display size or the upscaler's method or quality.
 */
namespace LegacyRenderScale
{
	using Ratios = Snapshot::FrameCamera::Ratios;

	/** @brief The render frame's ratios, and whether it draws at full size now. */
	struct Frame
	{
		Ratios ratios{};
		bool locked = true;  // full size now: before the world and after the upscale
		float Width() const { return locked ? 1.0f : ratios.width; }
		float Height() const { return locked ? 1.0f : ratios.height; }
	};

	/** @brief Installs the engine hooks guest and D3D11 need (precipitation, FaceGen). Upscaling's PostPostLoad. */
	void Install();

	/** @brief Zeroes fDRClampOffset and keeps the lens flare visibility pass off the render area. Upscaling's DataLoaded. */
	void DataLoaded();

	/**
	* @brief Records the frame's render/display ratio, moving the last one into the previous. Guest and D3D11 also write it to the
	* engine's state and lock it. a_renderSize is the size the ratio was made from. Upscaling::ConfigureUpscaling, game side.
	*/
	void Configure(RE::BSGraphics::State* a_state, float2 a_scale, float2 a_renderSize);

	/** @brief Guest and D3D11: sets the engine's ratios back to 1. Upscaling::PostDisplay. */
	void ResetEngine(RE::BSGraphics::State* a_state);

	/** @brief Guest and D3D11: locks the engine at full size after the upscale. Upscaling::PerformUpscaling. */
	void LockEngine();

	/**
	* @brief D3D11: the render size the frame draws at, from the settings Upscaling::ConfigureUpscaling read this frame. Graph modes
	* adopt it with the revision instead (Vars::RenderSize). Zero before the first frame and while Upscaling is not loaded.
	*/
	float2 ConfiguredRenderSize();

	/** @brief The last configured ratio (1 while Upscaling is not loaded). */
	float2 Configured();

	/** @brief The last configured ratios, with the one before as the previous. */
	Ratios ConfiguredRatios();

	/** @brief Starts the render frame's record with a_ratios, at full size until the world starts. Render owner. */
	void BeginFrame(const Ratios& a_ratios);

	/** @brief The upscaler ran (a_display false) or Upscaling::PostDisplay did (true, which also sets the ratios to 1). Render owner. */
	void PastUpscale(bool a_display);

	/**
	* @brief The render frame's ratios and phase. Graph modes: the frame's record, which only CS's render-side hooks move, so no engine
	* global is read back mid-frame. Plain D3D11: the engine's BSGraphics::State.
	*/
	Frame Current();

	/**
	* @brief How much of a screen target the frame's passes address: Current, with ratios of 1 in native, whose world targets are
	* render-sized. Shader rows, viewports and half-texel offsets read this.
	*/
	Frame Addressing();

	/** @brief The ratios for world viewports: the frame's until the upscale, then 1; always 1 in native. Render owner. */
	std::array<float, 2> ViewportRatios();
}
