#pragma once

#include <cstddef>
#include <string>
#include <vector>

/**
 * @brief The capture's poses/ section: enough to rebuild every nearby character's skinned geometry for each game update and each
 * render, offline (capture.py poses).
 *
 * It keeps each skin's mesh and named bones once. It keeps the bones' world transforms for each actor record that WriterPublish
 * publishes, and at the snapshot's capture, which comes after every writer of the update. For each render and each of the skins'
 * palette blocks it keeps the samples the presentation blend drew from and the blend factor. The uploaded rows are kept only when they
 * are neither those samples' blend nor a record's palette.
 *
 * It listens to the pose events (SceneRenderer/Observe/PoseEvents.h) while it records. tools/capture/poses.py reads the file.
 */
namespace PoseCapture
{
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
