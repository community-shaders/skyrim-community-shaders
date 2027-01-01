#pragma once

#include <cstdint>
#include <memory>

namespace RE
{
	class NiAVObject;
	class NiNode;
}

namespace SceneRenderer::SceneCapture
{
	struct Update;
	struct Records;
}

/**
 * @brief The engine's writes to the scene, as its hooks report them. A hook reads a value on the writer's thread right after the write
 * and logs it for the composer's lane (SceneTable.h). A hook that knows which value was written calls SceneValueLane.h itself.
 */
namespace SceneRenderer::ScenePublish
{
	struct PlacesRead;

	/** @brief At SceneTracker::PushUpdate. Reads what the update's fields name. */
	void NoteUpdate(const SceneCapture::Update& a_update);

	/** @brief After a particle system's update. Inside the Particles job its keys are published at the job's end, when all bounds are written. */
	void NoteParticleSystem(const RE::NiAVObject* a_system);

	/** @brief When SceneWriterFramework is elected. */
	void SubscribeWriters();

	/** @brief A writer moved a_key: publishes the watched bounds and placements that answer to it. a_read takes the placements too (SceneValueLane.h). */
	void PublishBounds(const void* a_key, PlacesRead* a_read = nullptr);

	/** @brief After NiAVObject::Update: everything under a_node, whatever its keys. */
	void PublishPlacementsUnder(const void* a_node);

	/**
	 * @brief Right after the engine attached a_child.
	 * @param a_ticket SceneCapture::NextSequence, taken under an open SequenceHold before a_inWorld was read.
	 * @param a_captured a_child's capture under a_ticket, or null to walk the subtree again.
	 * @param a_slot a_child's slot in its parent then.
	 */
	void NoteAttached(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld, std::uint64_t a_ticket,
		const std::shared_ptr<SceneCapture::Records>& a_captured, std::uint32_t a_slot);

	/** @brief Once, with the world root's capture, which an open SequenceHold spans. Brings what hangs there without an attach of its own. */
	void NoteWorldRoot(const RE::NiAVObject& a_root, const std::shared_ptr<SceneCapture::Records>& a_captured);

	/** @brief Right before the engine detaches a_child. The cost does not depend on the subtree's size. */
	void NoteDetaching(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld);

	/** @brief Right after, on the same thread. The caller holds a_child. */
	void NoteDetached(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent);

	/** @brief The engine moved children of a_node to other slots. */
	void NoteSlots(const RE::NiNode& a_node);

	/**
	 * @brief a_root entered a portal graph's always-render lists or left the last of them. That is an attach or detach for a root without
	 * a parent. One with a parent follows its child edits.
	 */
	void NoteAlwaysRender(const RE::NiAVObject& a_root, bool a_listed);
}
