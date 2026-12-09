#pragma once

// The drawn camera's frustum planes (Snapshot::FrameCamera::View()), for the render side's view tests. The portal programs and the
// fade CPU stage test the view the frame is drawn with, never the game camera's.

#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Snapshot/FrameCamera.h"

#include "RE/N/NiTransform.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace DCLF::Portals
{
	/** @brief a_view's frustum planes, as NiCullingProcess::SetFrustum builds them. False for an invalid view. Any thread. */
	inline bool ViewPlanes(const ::Snapshot::CameraView& a_view, ShadowCameras::Planes& a_out)
	{
		if (!a_view.valid)
			return false;
		RE::NiTransform world;
		world.rotate = a_view.rotation;
		world.translate = a_view.position;
		world.scale = 1.0f;
		ShadowCameras::FrustumPlanes(a_view.frustum, world, a_out);
		return true;
	}

	/** @brief The render frame's drawn camera's planes (FrameCamera::View()). Render owner. */
	inline bool DrawnPlanes(ShadowCameras::Planes& a_out) { return ViewPlanes(::Snapshot::FrameCamera::View(), a_out); }

	/** @brief Planes as the programs' header holds them (PortalModel::PlaneSet). */
	inline PortalModel::PlaneSet ToPlaneSet(const ShadowCameras::Planes& a_planes)
	{
		PortalModel::PlaneSet set;
		set.plane = a_planes.plane;
		set.mask = a_planes.mask;
		return set;
	}

	/**
	 * @brief Writes the drawn camera's planes into a main program encoding's header, the view PortalViewTest and PortalModel::Visible
	 * test. Native only, where the render frame builds its own camera; guest keeps the walk's, the game camera it draws with. True when
	 * written. Render owner.
	 */
	inline bool StampDrawnView(std::vector<std::uint32_t>& a_words)
	{
		ShadowCameras::Planes planes;
		if (!::Snapshot::FrameCamera::Owned() || a_words.size() < kPortalHeaderBytes / 4 || !DrawnPlanes(planes))
			return false;
		const auto set = ToPlaneSet(planes);
		std::memcpy(a_words.data(), &set, sizeof(set));
		return true;
	}
}
