#pragma once

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Gpu/SceneTree.h"

#include <functional>

/**
* The scene tree in the plugin. Hooks send it messages, the composer's lane (SceneTable.cpp) owns it, and any thread reads its versions.
*/
namespace SceneRenderer::ScenePublish
{
	class AttachValues;
}

namespace SceneRenderer::ScenePublish::TreeLane
{
	struct Types
	{
		using Ref = RE::NiPointer<RE::NiAVObject>;
		static constexpr std::size_t kObjectBuckets = 1u << 17, kReferenceBuckets = 1u << 12;
		static constexpr std::uint64_t kKeptFor = 60'000, kRound = 250;                                             // milliseconds
		static Ref Hold(const void* a_key) { return Ref(static_cast<RE::NiAVObject*>(const_cast<void*>(a_key))); }  // lifetime-ok: the message's records hold it
	};
	using Tree = SceneTree<Types>;

	/** @brief Once, before any hook sends. */
	void Install(void (*a_wake)());

	/** @brief What is in the world without a parent in the engine. */
	enum class Root
	{
		World,
		Listed,     // a portal graph's always-render list holds it
		Particles,  // the particle system manager's masters
		Shared,     // the fade node that properties without one name
		kCount
	};

	// ---- Hooks, any thread ----

	/**
	 * @brief a_root hangs under a_parent, with the subtree a_captured took after a_number and a_values read after it. An open SequenceHold spans
	 * them and this call. a_captured keeps what it recorded alive until a version of the tree has it.
	 */
	void Attached(const RE::NiAVObject& a_root, const void* a_parent, std::uint32_t a_slot, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records> a_captured,
		std::shared_ptr<const AttachValues> a_values);
	void Attached(const RE::NiAVObject& a_root, Root a_under, std::uint64_t a_number, std::shared_ptr<const SceneCapture::Records> a_captured, std::shared_ptr<const AttachValues> a_values);
	/** @brief For an attach that has no capture. */
	std::shared_ptr<const SceneCapture::Records> Capture(const RE::NiAVObject& a_root);
	/** @brief Before the engine takes a_child from its parent, or when a listed root leaves its list. a_listed: the list keeps it in the world. */
	void Leaving(const RE::NiAVObject& a_child, bool a_listed);
	/** @brief After the engine took a_child from a_parent. The caller holds a_child. */
	void Left(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent);

	/** @brief After the engine moved a_node's children to other slots. */
	void Slots(const RE::NiNode& a_node);

	/** @brief For the scene's events and the tree: whoever lets go last gives the references to the engine lane. */
	std::shared_ptr<SceneCapture::Records> Share(std::unique_ptr<SceneCapture::Records> a_records);

	// ---- The lane ----

	/**
	 * @brief Applies the messages sent so far while a_more(), then makes a version. False with messages left. a_floor: SceneCapture::SequenceFloor
	 * from before the call. a_values takes each attach's values once the tree has its objects. a_tidy: also take apart what left the world.
	 */
	bool Pass(std::uint64_t a_floor, const std::function<bool()>& a_more, const std::function<void(const AttachValues&)>& a_values, bool a_tidy);
	Tree& LaneTree();
	/** @brief Any thread. */
	Tree::Reader Read();
	/** @brief Any thread. Every attach numbered below it is in the newest version. Read it before the version. */
	std::uint64_t Applied();
}
