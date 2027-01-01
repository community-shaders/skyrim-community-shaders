#pragma once

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Observe/MirrorEvents.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "Snapshot/ShadowCameras.h"

#include <vector>

#include <cstdint>

namespace DCLF::Diagnostics
{
	/** @brief Scene points that carry no data. Coordinator thread unless noted. */
	enum class ScenePoint : std::uint8_t
	{
		MirrorCheckPoint,  // at a pass's end (its events all drained)
		MirrorProbePoint,  // game thread, in the game half, the live scene captured for the mirror's observers
		SceneLaneWork,     // after a pass's scene work, on the scene lane (the diagnostic capture's lane work)
	};

	// Scene hook points. Each runs on its Notify's thread, which is the coordinator's pass unless noted, and reads the
	// coordinator's state through SceneView. Mirror writes and probe points.

	/** @brief A hook's update was applied to the mirror. `key` is null when the mirror holds no record. */
	struct MirrorUpdateApplied
	{
		SceneRenderer::RecordType type;
		const void* key;
		std::uint32_t fields;
	};

	/**
	 * @brief A geometry slot was given a shape's mesh, or an object now draws from another slot than before. `object` is ~0 for the first.
	 * The buffers are the slot's, as the tables have them.
	 */
	struct MeshSlotWritten
	{
		const void* shape;
		std::uint32_t object;
		std::uint32_t slot;
		const SceneRenderer::GeometryBuffers& buffers;
		const std::shared_ptr<const void>& vertexOwner;
	};

	/** @brief First in the coordinator's event drains. */
	struct EventsCollecting
	{
		Scene::Coordinator& store;
	};

	/** @brief A batch was applied to the mirror. */
	struct MirrorEventsApplied
	{
		Scene::Coordinator& store;
	};
}
