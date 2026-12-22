#pragma once

// FirstPerson: DCLF draws the player's first-person skeleton
// (arms, weapons, shield, magic hands) as a view of the one scene. Its members are found under the first-person root
// and drawn by two epochs, one at the depth commit and one at the colour render.
// Core keeps what every bucketed view shares, keyed by the view's slot (SceneRenderer/Render/Views/ViewSlots.h, SceneRenderer/Extensions/Views.h).
// See dclf-architecture.md, "First person as a view bit".

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace DCLF::Features::FirstPerson
{
	// First person's view set, from its registration at install. Read-only after.
	inline Api::ViewSetId gView;

	// BuildDrawsCS.hlsl mirrors kViewFirstPerson. Features/Manifest.cpp checks both against Core's values.
	inline constexpr std::uint8_t kSetFirstPerson = 1u << 6;
	inline constexpr std::uint32_t kViewFirstPerson = 1u << 11;
	// Sits above Core's ForwardPipelineKey bits. Its value is part of the keys' recipe ids.
	inline constexpr std::uint32_t kForwardKeyFirstPerson = 4;

	Api::Feature Feature();

	/** @brief The game half's frame start: the latch and the skeleton's walk, for TakeTicketPart. */
	void BeginGameFrame(const Api::ViewPointContext& a_context);
	/** @brief The game half, at the ticket: what BeginGameFrame took. */
	std::shared_ptr<const void> TakeTicketPart();
	/** @brief The render half's frame start, from the ticket's part: targets, pipelines and the target import. */
	void BeginFrame(const Api::ViewPointContext& a_context);
	bool Covered(const Api::ViewCoverage& a_coverage);
	void CaptureRoot(Api::ViewRootCapture& a_capture);
	void CullHiddenSkeleton(Api::CullHiddenNodes& a_nodes);

	void TakeDepthRange(bool a_controlDriven);
	/**
	 * @brief The first-person cull's point: the hidden bits under the first-person root as the culls left them, for the next frame's
	 * capture. Game thread, where RenderDepth's first-person block would run.
	 */
	void CullPoint();
	/**
	 * @brief RenderDepth's first-person draw point (its first-person block, after the first-person cull): the depth range. The
	 * driver's RenderDepth calls it, on the render thread.
	 */
	void DepthDrawPoint(bool a_controlDriven);
	void ExecuteDepth(const Api::ViewPointContext& a_context);
	void ExecuteColour();
	/**
	 * @brief Render thread, after ExecuteDepth. The camera this frame's first-person depth was drawn with: the view projection by rows, with the
	 * frame's jitter, around the eye. a_depthRange: the largest depth of its viewport. False when the frame drew none.
	 */
	bool DrawnCamera(std::array<float, 16>& a_viewProj, RE::NiPoint3& a_eye, float& a_depthRange);
	/**
	 * @brief Main::RenderFirstPersonView's draw point (its first-person accumulator render): the colour epoch. The
	 * driver's RenderFirstPersonView calls it. Render thread.
	 */
	void ColourDrawPoint();
	std::string Report();

	void InstallHooks(Api::InstallContext& a_context);
	// Must run before any hook is written.
	void PreflightHooks();

	/** @brief The first-person subtree's logs, subscribed to Core's root view events. */
	void SubscribeRootViewChecks();
}
