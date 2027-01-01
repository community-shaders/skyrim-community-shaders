#pragma once

// The post slot between the scene's builder and the frames: the newest scene fragment that no Begin and no ticket took yet.

#include "RenderGraph/Frame/Revision.h"

#include <cstdint>
#include <optional>
#include <utility>

namespace SceneRenderer::ScenePost
{
	using Fragment = RenderGraph::Frame::Revision::Fragment;

	/** @brief Any thread. Replaces a scene posted and not yet taken. One of an ended world is passed over instead. */
	void Post(Fragment a_scene);

	/** @brief Any thread. Takes the newest posted scene. A stale one is passed over instead (PassOverStale). */
	std::optional<Fragment> Take();

	/** @brief Any thread. Passes a_scene over when its world ended, and says whether it did. */
	bool PassOverEnded(std::optional<Fragment>& a_scene);

	/**
	 * @brief Any thread, for a scene that no Begin was handed. Passes it over when its world ended or a newer scene was taken, and says whether
	 * it did. A ticket holds a scene while the builder posts the next one, which a Begin without that ticket can take first.
	 */
	bool PassOverStale(std::optional<Fragment>& a_scene);

	/** @brief Any thread. A scene that no Begin was handed goes back to the slot, or is released when a newer one was taken or posted. */
	void Return(Fragment a_scene);

	/** @brief Any thread. A Begin took the scene with this serial, or it was passed over. A late lower serial changes nothing. */
	void NoteTaken(std::uint64_t a_serial);

	/** @brief Any thread. The newest serial that NoteTaken got. The builder's gate stays closed until it reaches the last posted one. */
	std::uint64_t NewestTaken();

	/** @brief Any thread. For the holder table's count. */
	bool Posted();
}
