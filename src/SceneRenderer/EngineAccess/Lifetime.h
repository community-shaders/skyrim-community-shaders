#pragma once

// Engine object lifetimes: which engine pointers DCLF may follow, and when.
//
// DCLF keeps engine objects past the engine's own use of them: geometries in kept sets, properties in shading items, nodes in records.
// A kept object stays alive, but the raw pointers inside it do not. The engine never clears some of them and does not hold what they
// name. A pointer of that kind may name freed memory, and following it reads garbage, or makes a virtual call into nothing.
//
// The rules:
// - A pointer DCLF stores is either held (an NiPointer, a com_ptr) or a key. A key is compared and hashed, never followed. Store keys
//   as EngineKey, which cannot be followed.
// - The engine's unowned fields are read only through the accessors here. Each accessor checks what makes the read safe.
// - A pointer an engine hook passes is alive for the hook's call. Take a reference to keep it, or a key to name it.
// - Anything else needs Unchecked(pointer, "why it is alive"), so a reviewer can find it.
// - tools/check-engine-lifetimes.py fails CI on new raw reads of these fields outside this file.
//
// Engine facts these rules rest on (Ghidra, SE 1.5.97 and AE 1.6.1170):
// - Every way a node lets go of a child clears the child's parent (+0x30) and sets its parent index (+0x38) to 0xFFFFFFFF before it
//   releases its reference: NiNode's destructor (AE 0x140d1e930; SE 0x140c59230, through 0x140c58020), DetachChild (slots 0x37,
//   0x38), DetachChildAt (0x39, 0x3A) and SetAt (0x3B, 0x3C, for the child it replaces). So a held object's parent chain names only
//   live nodes. BSParticleSystemManager::AttachChild never sets parent: its children look detached, which is the safe side.
// - The chain is only stable while no other thread changes the graph: the engine's own threads at engine time, or DCLF's sync
//   points (the copy group, the seal). A walk elsewhere can race a detach.
// - BSShaderProperty::fadeNode, NiSkinInstance::bones and boneWorldTransforms, BSLightingShaderProperty::emissiveColor and
//   NiAVObject's user data are raw and unowned, and the engine does not clear them when what they name goes away.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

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
	/**
	 * @brief An engine object's identity: compared and hashed, never followed. Keeps a record's key from being cast back into a pointer
	 * whose object may be gone. Raw() gives the address for maps keyed by const void*.
	 */
	template <class T>
	class EngineKey
	{
	public:
		constexpr EngineKey() noexcept = default;
		constexpr explicit EngineKey(const T* a_object) noexcept :
			address(a_object)
		{}

		constexpr const void* Raw() const noexcept { return address; }
		constexpr explicit operator bool() const noexcept { return address != nullptr; }
		constexpr bool operator==(const EngineKey&) const noexcept = default;
		constexpr bool operator==(const void* a_address) const noexcept { return address == a_address; }

	private:
		const void* address = nullptr;
	};

	/**
	 * @brief Marks a raw engine pointer whose object the caller knows is alive, with the reason. Changes nothing at run time: it is
	 * there so a reviewer, and tools/check-engine-lifetimes.py, can find every such claim.
	 */
	template <class T, std::size_t N>
	constexpr T* Unchecked(T* a_object, const char (&)[N]) noexcept
	{
		return a_object;
	}

	/** @brief True when a_node is one of a_object's parents. Safe where the chain is stable (see the file comment). */
	bool OnChain(const RE::NiAVObject& a_object, const void* a_node);

	/**
	 * @brief a_property's fade node, only when it is one of a_geometry's parents (a parent owns its children, so such a node is
	 * alive) or the engine's shared empty fade node (EmptyFadeNode, alive for the process). Null otherwise: off the chain, the node may be freed (a kept weapon after its actor's 3D was released). Off-chain nodes
	 * are counted (TakeCounts). a_property is a_geometry's shader property or its layer's.
	 */
	RE::BSFadeNode* FadeNodeOf(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property);

	/** @brief a_property's fade node as a key, never followed: for comparing with records. */
	EngineKey<RE::BSFadeNode> FadeNodeKeyOf(const RE::BSShaderProperty* a_property);

	/**
	 * @brief The reference whose 3D a_node is (its user data), only while a_node is attached. A detached node DCLF keeps can outlive
	 * its reference. Inside an engine hook on a node the engine has not attached yet, use ReferenceAtHook.
	 */
	RE::TESObjectREFR* ReferenceOf(const RE::NiAVObject& a_node);

	/** @brief a_node's user data inside an engine hook that passed a_node: the engine is working on the node, so its reference is alive. */
	RE::TESObjectREFR* ReferenceAtHook(const RE::NiAVObject& a_node);

	/**
	 * @brief True when a_geometry's skin bones may be read for a_reference: the geometry is under the reference's current 3D (third or
	 * first person), whose skeleton the bones are in. A skinned geometry kept from an earlier 3D (Reset3D, a race change, Disable then
	 * Enable) keeps raw bone pointers into that 3D's freed skeleton. Call where a_reference is alive, such as its update, and the
	 * chain is stable. Refusals are counted (TakeCounts).
	 */
	bool SkinBonesReadable(const RE::BSGeometry& a_geometry, const RE::TESObjectREFR& a_reference);

	/** @brief What the accessors refused since the last TakeCounts. The freed counts need the check (EnableCheck). */
	struct Counts
	{
		std::uint64_t offChainFadeNodes = 0;  // fade nodes FadeNodeOf found off their geometry's chain
		std::uint64_t freedFadeNodes = 0;     // of those, ones that named a freed object
		std::uint64_t unreadableSkins = 0;    // skinned geometries SkinBonesReadable refused
		std::uint64_t freedSkins = 0;         // of those, ones whose first bone was a freed object
		std::uint64_t persistent = 0;         // geometries refused for a freed pointer in this window and every window for 10 s or more
		std::string examples;                 // the first refusals that named freed objects, with what named them
	};
	/**
	 * @brief The counts since the last call, then resets them. A geometry counts as persistent when it was refused for a freed pointer
	 * in each call's window for 10 s or more: DCLF kept it long after the release its detach should have followed.
	 */
	Counts TakeCounts();

	/**
	 * @brief CS_DCLF_LIFETIME_CHECK: from now, freed engine objects' addresses are remembered (NoteFreed), so a refused pointer is
	 * reported as freed or alive. Once, before any NoteFreed.
	 */
	void EnableCheck();
	/** @brief Whether EnableCheck ran. */
	bool CheckEnabled();
	/**
	 * @brief Remembers a_object as freed. Called from the NiRefObject::DeleteThis patch, before the destructor. Any thread. The table
	 * is lossy: a later free in the same slot replaces it, so "not freed" means "not seen freed".
	 */
	void NoteFreed(const void* a_object);
}

template <class T>
struct std::hash<SceneRenderer::Engine::Lifetime::EngineKey<T>>
{
	std::size_t operator()(const SceneRenderer::Engine::Lifetime::EngineKey<T>& a_key) const noexcept { return std::hash<const void*>{}(a_key.Raw()); }
};
