#pragma once

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneTree.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/**
* The scene tree in the plugin (dclf.tree_index): the engine hooks send it messages, the composer's lane (ScenePublish.cpp) owns it, and any
* thread reads its versions. No frame reads it: it can be compared with the scene index (SceneTreeCheck.h).
*/
namespace DCLF::ScenePublish::TreeLane
{
	struct Types
	{
		using Ref = RE::NiPointer<RE::NiAVObject>;
		static constexpr std::size_t kObjectBuckets = 1u << 17, kReferenceBuckets = 1u << 12;
		static Ref Hold(const void* a_key) { return Ref(static_cast<RE::NiAVObject*>(const_cast<void*>(a_key))); }  // lifetime-ok: the message's records hold it
	};
	using Tree = SceneTree<Types>;

	/** @brief Whether a reference of this form type is one whose objects the main thread writes. */
	using MainOwned = bool (*)(const void* a_reference, RE::FormType a_type);

	/** @brief Once, before any hook sends. a_wake asks for a pass of the lane. */
	void Install(MainOwned a_mainOwned, void (*a_wake)());
	bool On() noexcept;

	/** @brief What else is in the world than what hangs under the world root, and has no parent in the engine. */
	enum class Root
	{
		World,      // the world root itself
		Listed,     // a portal graph's always-render list holds it
		Particles,  // the particle system manager's masters
		kCount
	};

	// ---- Hooks, any thread ----

	/**
	* @brief a_root hangs under a_parent, in a_slot, with the subtree a_captured took after a_number. An open SequenceHold spans both and this
	* call. a_captured keeps what it recorded alive until the lane has it.
	*/
	void Attached(const RE::NiAVObject& a_root, const RE::NiAVObject& a_parent, std::uint32_t a_slot, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records> a_captured);
	/** @brief As Attached, for what has no parent. Null records: the subtree is read here. */
	void Attached(const RE::NiAVObject& a_root, Root a_under, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records> a_captured = nullptr);
	/** @brief Before the engine takes a_child from its parent, or at a listed root's exit from its list. a_listed: it stays in the world by the list. */
	void Leaving(const RE::NiAVObject& a_child, bool a_listed);
	/** @brief After the engine took a_child from a_parent, with a_child held by the caller. It isn't destroyed on this thread for that hold. */
	void Left(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent);

	/** @brief a_records for the scene's events and, when on, for the tree too: whoever lets go last gives their references to the engine lane. */
	std::shared_ptr<SceneCapture::Records> Share(std::unique_ptr<SceneCapture::Records> a_records);

	// ---- The lane ----

	/** @brief The messages sent so far, then a version of what they changed, while a_more(). False with messages left. */
	bool Pass(const std::function<bool()>& a_more);
	/** @brief An update's seal was taken: the busiest update is counted from one to the next. */
	void NoteSeal();
	/** @brief Any thread. */
	Tree::Reader Read();
	/** @brief The number of the world root's own capture, 0 before it. */
	std::uint64_t FirstCapture();
	/** @brief A writer's publish named a_key: counts whether the tree has it. Any thread. */
	void NotePublish(const void* a_key, bool a_indexHas);

	std::string Stats();
}
