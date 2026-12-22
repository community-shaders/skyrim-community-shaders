#pragma once

#include <cstddef>
#include <string>
#include <vector>

/**
 * @brief The capture's poses/ section: enough to rebuild every nearby character's skinned geometry for each game update and each
 * render of the window, offline (tools/dclf-capture-poses.py).
 *
 * Once per skin it keeps the skin's mesh (its bind transforms, triangles and the vertices as CS draws them, shared meshes once) and
 * the skeleton bones the skin names (name, parent). Then every time a bone pose is taken it keeps the bones' world transforms:
 * - each actor record WriterPublish publishes (its source names the stage: the actor's world pass job, the player's 3D update, the
 *   sync point's republish, another writer's root update);
 * - the snapshot's capture, after every writer of the update.
 * For each render it keeps, per palette block of those skins, which samples the presentation blend drew from and its blend factor,
 * and the uploaded rows themselves whenever they are neither those samples' blend nor a record's palette.
 *
 * It listens to the renderer's pose events (SceneRenderer/Observe/PoseEvents.h) while it records.
 *
 * With CS_CAPTURE_BONE_WATCH set, hardware data breakpoints on the player's named bones log every write to them with the writer's
 * code address and callers. The format is in docs/development/diagnostic-capture.md.
 */
namespace PoseCapture
{
	/** @brief Install only: subscribes to the pose events and the snapshot's capture, and sets the faults CS_CAPTURE_POSE_FAULT names. */
	void Install();

	/** @brief Whether a capture is recording poses. Any thread. */
	bool Recording() noexcept;

	/** @brief Starts recording. Render thread. */
	void Begin();

	struct Result
	{
		std::string state;             // for the manifest
		std::vector<std::byte> bytes;  // poses.bin
	};
	/** @brief Stops recording and takes what it recorded. Render thread. */
	Result End();
	/** @brief Stops recording and drops what it holds. Render thread. */
	void Cancel();
}
