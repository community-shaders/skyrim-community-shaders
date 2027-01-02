#pragma once

// The walk of a menu's scene graph that its colour pass, its shadow maps and the local map share.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace DCLF::Features::MenuViews::Scenes::Native
{
	/** @brief What a cull does at the nodes it visits, beyond skipping hidden subtrees and following a switch node's active child. */
	struct SceneWalk
	{
		const RE::NiCamera* billboards = nullptr;          // billboards turn to this camera. Null: they stay as they are
		std::vector<const RE::NiNode*>* groups = nullptr;  // takes each BSOrderedNode, whose index is its geometry's group
	};

	template <class Keeps, class Visit>
	void WalkChildren(RE::NiNode& a_node, const SceneWalk& a_walk, const Keeps& a_keeps, const Visit& a_visit, std::int32_t a_group = -1);

	/**
	 * @brief Calls a_visit(geometry, group) for the geometry under a_object, depth first in scene order, as the engine's cull registers it.
	 * A hidden object, or one a_keeps refuses, is skipped with everything under it. The group is that of the nearest BSOrderedNode
	 * above (StartGroupingAlphas, AE 107670), -1 for none.
	 */
	template <class Keeps, class Visit>
	void WalkScene(RE::NiAVObject* a_object, const SceneWalk& a_walk, const Keeps& a_keeps, const Visit& a_visit, std::int32_t a_group = -1)
	{
		if (!a_object || a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden) || !a_keeps(*a_object))
			return;
		if (auto* geometry = a_object->AsGeometry())
			a_visit(*geometry, a_group);
		else if (auto* node = a_object->AsNode())
			WalkChildren(*node, a_walk, a_keeps, a_visit, a_group);
	}

	/** @brief WalkScene for what is under a_node, which is itself not tested. */
	template <class Keeps, class Visit>
	void WalkChildren(RE::NiNode& a_node, const SceneWalk& a_walk, const Keeps& a_keeps, const Visit& a_visit, std::int32_t a_group)
	{
		auto& children = a_node.GetChildren();
		if (auto* switchNode = netimmerse_cast<RE::NiSwitchNode*>(&a_node)) {
			const auto index = switchNode->GetSwitchRuntimeData().index;
			if (index >= 0 && static_cast<std::size_t>(index) < children.size())
				WalkScene(children[static_cast<std::uint16_t>(index)].get(), a_walk, a_keeps, a_visit, a_group);
			return;
		}
		static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
		if (a_walk.groups && a_node.GetRTTI() == orderedRtti.get()) {
			a_group = static_cast<std::int32_t>(a_walk.groups->size());
			a_walk.groups->push_back(&a_node);
		}
		// A billboard turns to the culling camera in its OnVisible (AE 71063): its rotation (SE 69681, AE 71061) turns the node and updates
		// its children's world transforms, a CPU side effect of the cull the draws need.
		if (a_walk.billboards && netimmerse_cast<RE::NiBillboardNode*>(&a_node)) {
			static const REL::Relocation<void (*)(RE::NiNode*, const RE::NiCamera*)> rotateToCamera{ RELOCATION_ID(69681, 71061) };
			rotateToCamera(&a_node, a_walk.billboards);
		}
		for (auto& child : children)
			WalkScene(child.get(), a_walk, a_keeps, a_visit, a_group);
	}
}
