#pragma once

// Portals: DCLF's port of the main camera's portal and occluder walk (PortalViews), Main::IsRoomVisible answered from it
// (RoomVisibility). The feature is the main cull input. Its programs buffer is uploaded with the depth commit and
// read by FadeStateCS and BuildDraws' phase 1.
// Its early hooks thunk Main::Update's call of FUN_1401a43c0. The entry ownership requires this, so without this feature DCLF owns no scene entry.
// Features/LocalLights calls PortalViews directly for per-light walks. Included by the feature's sources only.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Portals
{
	Api::Feature Feature();

	void RegisterPrograms(Api::InstallContext& a_context);
	int PortalTest(std::span<const std::uint32_t> a_programs, std::uint32_t a_program, const float a_centre[3], float a_radius,
		std::uint32_t a_nodeFlags, std::string& a_why);

	// Self-scheduled every 300 published VisibleSets.
	void RoomVisibilityLines();

	/**
	 * @brief At install, when SceneWriterFramework grants cell-placement-calls: keeps the last room placements in interiors with
	 * rooms for the diagnostic capture, and with CS_DCLF_PORTAL_DUMP=2 logs each one (Diagnostics/RoomPlacementTrace.cpp).
	 */
	void InstallRoomPlacementTrace();

	/** @brief Whether the engine's main camera walk runs (d3d11), so its visibility map is this update's. */
	bool EngineWalkKept();
}
