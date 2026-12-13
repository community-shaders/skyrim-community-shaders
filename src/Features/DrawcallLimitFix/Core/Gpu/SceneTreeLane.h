#pragma once

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneTree.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneTreeCheck.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/**
* The scene tree in the plugin: the engine hooks send it messages, the composer's lane (ScenePublish.cpp) owns it, and any
* thread reads its versions. dclf.tree_check compares it with a plain copy that gets the same messages (SceneTreeCheck.h).
*/
namespace DCLF::ScenePublish
{
	struct AttachValues;
}

namespace DCLF::ScenePublish::TreeLane
{
	struct Types
	{
		using Ref = RE::NiPointer<RE::NiAVObject>;
		static constexpr std::size_t kObjectBuckets = 1u << 17, kReferenceBuckets = 1u << 12;
		static constexpr std::uint64_t kKeptFor = 60'000, kRound = 250;                                             // milliseconds
		static Ref Hold(const void* a_key) { return Ref(static_cast<RE::NiAVObject*>(const_cast<void*>(a_key))); }  // lifetime-ok: the message's records hold it
		static bool OnlyHolder(const Ref& a_ref) { return a_ref->GetRefCount() == 1; }
	};
	using Tree = SceneTree<Types>;

	/** @brief Whether a reference of this form type is one whose objects the main thread writes. */
	using MainOwned = bool (*)(const void* a_reference, RE::FormType a_type);

	/** @brief Once, before any hook sends. a_wake asks for a pass of the lane. a_checked: Compare will be called. */
	void Install(MainOwned a_mainOwned, void (*a_wake)(), bool a_checked);

	/** @brief What else is in the world than what hangs under the world root, and has no parent in the engine. */
	enum class Root
	{
		World,      // the world root itself
		Listed,     // a portal graph's always-render list holds it
		Particles,  // the particle system manager's masters
		Shared,     // the fade node that properties without one name
		kCount
	};

	// ---- Hooks, any thread ----

	/**
	* @brief a_root hangs under a_parent, in a_slot, with the subtree a_captured took after a_number, and a_values read after it. An open
	* SequenceHold spans all of them and this call. a_captured keeps what it recorded alive until a version of the tree has it.
	*/
	void Attached(const RE::NiAVObject& a_root, const RE::NiAVObject& a_parent, std::uint32_t a_slot, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records> a_captured,
		std::shared_ptr<const AttachValues> a_values);
	/** @brief As Attached, for what has no parent. */
	void Attached(const RE::NiAVObject& a_root, Root a_under, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records> a_captured, std::shared_ptr<const AttachValues> a_values);
	/** @brief a_root's subtree as it is now, for an attach that has no capture. */
	std::shared_ptr<const SceneCapture::Records> Capture(const RE::NiAVObject& a_root);
	/** @brief Before the engine takes a_child from its parent, or at a listed root's exit from its list. a_listed: it stays in the world by the list. */
	void Leaving(const RE::NiAVObject& a_child, bool a_listed);
	/** @brief After the engine took a_child from a_parent, with a_child held by the caller. It isn't destroyed on this thread for that hold. */
	void Left(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent);

	/** @brief After the engine moved a_node's children to other slots, in the world. */
	void Slots(const RE::NiNode& a_node);

	/** @brief a_records for the scene's events and the tree: whoever lets go last gives their references to the engine lane. */
	std::shared_ptr<SceneCapture::Records> Share(std::unique_ptr<SceneCapture::Records> a_records);

	// ---- The lane ----

	/**
	* @brief The messages sent so far, then a version of what they changed, while a_more(). False with messages left. a_floor is
	* SceneCapture::SequenceFloor from before the call. a_values takes each attach's values once the tree has its objects. a_tidy: what left the
	* world is taken apart as well, which no reader waits for.
	*/
	bool Pass(std::uint64_t a_floor, const std::function<bool()>& a_more, const std::function<void(const AttachValues&)>& a_values, bool a_tidy);
	/** @brief Between the passes. */
	Tree& LaneTree();
	/** @brief The tree against the plain scene, as PlainScene::Compare. */
	bool Compare(const std::function<const SortPlace*(const void*)>& a_place, TreeReport& a_report);
	/** @brief An update's seal was taken: the busiest update is counted from one to the next. */
	void NoteSeal();
	/** @brief Any thread. */
	Tree::Reader Read();
	/** @brief Every attach numbered below it is in the newest version. Any thread: read it before the version. */
	std::uint64_t Applied();
	/** @brief The number of the world root's own capture, 0 before it. */
	std::uint64_t FirstCapture();

	std::string Stats();
}
