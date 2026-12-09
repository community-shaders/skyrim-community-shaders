#pragma once

// The drawn camera's view (Snapshot::FrameCamera::View()) for the render side's tests. The fade CPU stage culls by its planes, and the
// portal programs come from a walk of the graph's copy at the drawn camera (DrawnPrograms), never from the game camera's.

#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Snapshot/FrameCamera.h"

#include "RE/N/NiTransform.h"

#include <cstdint>
#include <memory>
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

	/** @brief The main programs walked at one drawn camera. */
	struct DrawnWalk
	{
		std::uint64_t generation = 0;       // the context whose graph copy was walked
		std::vector<std::uint32_t> words;   // its encoding, in the context's numbering, the drawn camera's planes in the header
		std::vector<std::int32_t> reached;  // the rooms the walk reached, as graph room indexes (-1: not in the graph's list)
		bool unbound = false;               // it reached unbound space
		double ms = 0.0;
	};

	/**
	 * @brief The caller's frame's main programs, walked on the render side from its context's graph copy (PortalViews::FrameContext) at
	 * the drawn camera (View()): the drawn eye, rotation and frustum. Native only; null in guest, which draws the game camera and uses
	 * the game walk's words, and without a copy or a valid view. One walk per context and camera, shared by every caller. Any thread.
	 */
	std::shared_ptr<const DrawnWalk> DrawnPrograms();

	/** @brief Replaces a_words, the frame's context's programs, with DrawnPrograms' words. True when replaced. Any thread. */
	bool UseDrawnPrograms(std::vector<std::uint32_t>& a_words);
}
