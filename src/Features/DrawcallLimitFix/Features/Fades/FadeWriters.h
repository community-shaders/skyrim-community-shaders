#pragma once

// Hooks that make DCLF the only writer of the fades on the roots it lists. The animation job's fade updates are queued for FadeStateCS
// to repeat.

#include "Features/DrawcallLimitFix/Features/Fades/FadeRecords.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer::SceneCapture
{
	struct NodeRecord;
}

namespace DCLF::Features::Fades
{
	/** @brief Main thread, at Main::Update's entry. */
	void WriteFadeWriters();
	/**
	 * @brief Whether a_node is a listed root, whose fade only DCLF writes. The main thread and the engine's own jobs, for which the published
	 * tables are kept.
	 */
	bool FadeWrittenByDclf(const void* a_node);
	/** @brief The generation a_node is listed with, or 0 when it is not listed. Callers as FadeWrittenByDclf's. */
	std::uint32_t WrittenFadeGeneration(const void* a_node);
	/** @brief Main thread. Whether a_node is a listed root that shows nothing at the fade the write-back last left on it. */
	bool WrittenFadeHides(const RE::NiAVObject& a_node);

	/**
	 * @brief One fade update of the animation job, with the root's slot in the writer tables. Readers of other tables take the slot only if the
	 * node and generation still match there. A folded batch holds each root once.
	 */
	struct AnimatedFadeRoot
	{
		const void* node = nullptr;
		std::uint32_t slot = 0;
		std::uint32_t generation = 0;
		std::uint32_t updates = 1;
	};
	/** @brief The animation job's fade updates of one game update, or of several when a ticket no render took folds into the next. */
	struct AnimatedBatch
	{
		std::vector<AnimatedFadeRoot> roots;
		AnimatedFadeInputs inputs{};
		std::uint64_t serial = 0;  // grows with each batch, folds included
	};
	/**
	 * @brief Render side. The rendered ticket's batch, or null when this render or an earlier one took it. FadeStateCS's commit and the CPU
	 * stage's kick both ask, and the first one gets it.
	 */
	std::shared_ptr<const AnimatedBatch> TakeAnimatedBatch();
	/** @brief Render side. The CPU stage's observer frame steps the batch a frame later. */
	void KeepAnimatedBatchForObserver(std::shared_ptr<const AnimatedBatch> a_batch);
	std::shared_ptr<const AnimatedBatch> TakeObserverAnimatedBatch();
	/** @brief A batch's updates per root slot of the frame's tables. Slots are sorted and unique. */
	struct AnimatedStamps
	{
		std::vector<std::uint32_t> slots;
		std::vector<std::uint32_t> counts;  // per entry of slots
	};
	/** @brief Render side. Leaves out slots whose node or generation the frame's tables no longer list. */
	void CountAnimatedRoots(std::span<const AnimatedFadeRoot> a_roots, AnimatedStamps& a_stamps);

	/**
	 * @brief The distance at which the engine's fade value falls below the fade-out threshold. Positive values scale with the camera's LOD
	 * factor, negative ones have a constant folded in, and 0 means never.
	 */
	float FadeDistanceOf(const SceneCapture::NodeRecord& a_root);
}
