// Engine object lifetimes. Lifetime.h describes the rules.

#include "SceneRenderer/EngineAccess/Lifetime.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Walkers.h"

namespace SceneRenderer::Engine::Lifetime
{
	bool OnChain(const RE::NiAVObject& a_object, const void* a_node)
	{
		if (!a_node)
			return false;
		std::uint32_t depth = 0;
		for (const RE::NiAVObject* at = a_object.parent; at && depth < kMaxParentDepth; at = at->parent, ++depth)
			if (at == a_node)
				return true;
		return false;
	}

	RE::BSFadeNode* FadeNodeOf(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property)
	{
		auto* fadeNode = a_property ? a_property->fadeNode : nullptr;  // lifetime-ok: the accessor
		if (!fadeNode)
			return nullptr;
		// The engine's shared empty fade node lives for the process and sits outside every scene graph.
		return fadeNode == EmptyFadeNode() || OnChain(a_geometry, fadeNode) ? fadeNode : nullptr;
	}

	const void* FadeNodeKeyOf(const RE::BSShaderProperty* a_property)
	{
		return a_property ? a_property->fadeNode : nullptr;  // lifetime-ok: the accessor, a key
	}

	RE::TESObjectREFR* ReferenceOf(const RE::NiAVObject& a_node)
	{
		return a_node.parent ? a_node.GetUserData() : nullptr;  // lifetime-ok: the accessor
	}

	bool SkinBonesReadable(const RE::BSGeometry& a_geometry, const RE::TESObjectREFR& a_reference)
	{
		const auto* thirdPerson = a_reference.Get3D(false);
		const auto* firstPerson = a_reference.Get3D(true);
		return (thirdPerson && OnChain(a_geometry, thirdPerson)) || (firstPerson && firstPerson != thirdPerson && OnChain(a_geometry, firstPerson));
	}
}
