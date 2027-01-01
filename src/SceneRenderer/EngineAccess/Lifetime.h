#pragma once

// Which engine pointers DCLF may follow, and when.
//
// A kept engine object stays alive, but some raw pointers inside it are neither held nor cleared by the engine, and may name freed
// memory. The rules:
// - A pointer DCLF stores is either held (an NiPointer, a com_ptr) or a key. A key is compared and hashed, never followed. Store keys
//   as const void*.
// - The engine's unowned fields are read only through the accessors here, which check what makes the read safe.
// - A pointer an engine hook passes is alive for the hook's call. Take a reference to keep it, or a key to name it.
// - Anything else needs a "lifetime-ok: why it is alive" comment on its line. tools/check-engine-access.py fails CI on new raw
//   reads of these fields outside this file.
//
// Engine facts these rules rest on (SE 1.5.97 and AE 1.6.1170):
// - Every way a node lets go of a child clears the child's parent (+0x30) and sets its parent index (+0x38) to 0xFFFFFFFF before it
//   releases its reference: NiNode's destructor (AE 70317; SE 68965, through SE 68944), DetachChild (slots 0x37,
//   0x38), DetachChildAt (0x39, 0x3A) and SetAt (0x3B, 0x3C, for the child it replaces). So a held object's parent chain names only
//   live nodes. BSParticleSystemManager::AttachChild never sets parent: its children look detached, which is the safe side.
// - The chain is only stable while no other thread changes the graph: the engine's own threads at engine time, or the main thread
//   in the update's game half. A walk elsewhere can race a detach.
// - BSShaderProperty::fadeNode, NiSkinInstance::bones and boneWorldTransforms, BSLightingShaderProperty::emissiveColor and
//   NiAVObject's user data are raw and unowned, and the engine does not clear them when what they name goes away.

#include <cstdint>

namespace RE
{
	class BSFadeNode;
	class BSGeometry;
	class BSShaderProperty;
	class NiAVObject;
	class NiSkinInstance;
	class TESObjectREFR;
}

namespace SceneRenderer::Engine::Lifetime
{
	/** @brief Safe where the chain is stable (see the file comment). */
	bool OnChain(const RE::NiAVObject& a_object, const void* a_node);

	/**
	 * @brief a_property's fade node when it is one of a_geometry's parents (a parent owns its children, so it is alive) or the engine's shared
	 * EmptyFadeNode. Null otherwise, since a node off the chain may be freed, as a kept weapon's is after its actor's
	 * 3D was released. a_property is a_geometry's shader property or its layer's.
	 */
	RE::BSFadeNode* FadeNodeOf(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property);

	/** @brief A key, for comparing with records. */
	const void* FadeNodeKeyOf(const RE::BSShaderProperty* a_property);

	/** @brief The user data, only while a_node is attached. A detached node DCLF keeps can outlive its reference. */
	RE::TESObjectREFR* ReferenceOf(const RE::NiAVObject& a_node);

	/**
	 * @brief Whether the geometry is under a_reference's current 3D (third or first person), whose skeleton its bones are in. One kept from
	 * an earlier 3D (Reset3D, a race change, Disable then Enable) keeps raw bone pointers into a freed skeleton. Call where a_reference is
	 * alive, such as its update, and the chain is stable.
	 */
	bool SkinBonesReadable(const RE::BSGeometry& a_geometry, const RE::TESObjectREFR& a_reference);
}
