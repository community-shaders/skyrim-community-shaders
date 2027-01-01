#pragma once

// The drawn camera (Snapshot::FrameCamera::View()) for the render side's tests: its planes and its portal programs.

#include "Snapshot/FrameCamera.h"
#include "Snapshot/ShadowCameras.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RE/N/NiTransform.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace DCLF::Portals
{
	inline RE::NiTransform CameraWorld(const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_eye)
	{
		RE::NiTransform world;  // its scale starts at 1
		world.rotate = a_rotation;
		world.translate = a_eye;
		return world;
	}

	/** @brief The drawn camera's planes, as NiCullingProcess::SetFrustum builds them. False without a valid view. Render owner. */
	inline bool DrawnPlanes(ShadowCameras::Planes& a_out)
	{
		const auto& view = ::Snapshot::FrameCamera::View();
		if (view.valid)
			ShadowCameras::FrustumPlanes(view.frustum, CameraWorld(view.rotation, view.position), a_out);
		return view.valid;
	}

	/** @brief The bytes a walk reads from an NiCamera (PortalWalk), for a_view. */
	std::array<std::byte, 0x188> CameraBytes(const ::Snapshot::CameraView& a_view);

	/** @brief The main programs walked at one drawn camera. */
	struct DrawnWalk
	{
		std::uint64_t generation = 0;       // the context whose graph copy was walked
		std::vector<std::uint32_t> words;   // its encoding, in the context's numbering, the drawn camera's planes in the header
		std::vector<std::int32_t> reached;  // the rooms the walk reached, as graph room indexes (-1: not in the graph's list)
		bool unbound = false;               // it reached unbound space
	};

	/**
	 * @brief The frame's main programs, from a walk of its context's graph copy at the drawn camera. Null without a copy or a valid view: the
	 * culls then use the frustum alone.
	 * One walk per context and camera, shared by every caller. Render owner.
	 */
	std::shared_ptr<const DrawnWalk> DrawnPrograms();
}
