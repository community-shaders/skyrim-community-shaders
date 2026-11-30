#pragma once

#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"

#include <cstdint>
#include <span>
#include <string>

namespace RE
{
	class BSGeometry;
	class NiAVObject;
}

/**
* @brief Writers publish (read-window-elimination.md 3.3, B3; rw-b3.md).
*
* A diagnostic (CS_WRITER_OBSERVE=1, off by default; nothing is hooked without it). At the end of each engine writer CS hooks, the
* placement rows of the movers it moved are copied into a CS-owned record per geometry, tagged with a sequence number. The records
* are keyed by FrameValues' move keys: a writer's key (its reference or node) names the movers whose rows it publishes.
*
* The frame values' sampling job (a copy group member) compares each due mover's live row and bone world transforms with its newest
* record and counts every mismatch by the writer of that record, split by whether the record was written since the last sampling
* job. A slice of the movers that are not due is checked too, which finds writes no key named. Graph place (list 3) and graph
* animation check whether anything changed since the last publish: a change there was made by a writer CS does not hook. Mismatches
* are logged by name. It shows which writers' records could stand in for the copy group's reads.
*
* Value writers and where they publish (SE / AE ids; the thread is the writer's):
* - world-pass: the cells' update passes (SWF_MOVE_SELECTIVE_UPDATE: the Dynamic node pass, SE 18458 +0xF5 / AE 18889 +0xF5, and
*   the animated references, SE 18463 +0x11F / AE 18894 +0x11A), job threads in Cell animations (list 4, after stage 5).
* - reference-3d: TESObjectREFR::Update3DPosition (SE 19115 / AE 19517), the caller's thread.
* - projectile: Projectile::Update3D (SE 42946 / AE 44126), the main thread.
* - havok-node: a node's transform from its rigid body (FUN_140ea55a0, SWF_HOOK_HAVOK_NODE_TRANSFORM), job threads in Animated cell
*   object update (list 6).
* - player-3d: the player's third-person 3D update in Non render-safe AI (SE 39446 +0x94 / AE 40522 +0x94), a job thread in list 6.
* - actor-update: an NPC's 3D root updated, by any caller: NiAVObject::Update (SE 68900 / AE 70251) and the bodies of NiNode's and
*   BSFadeNode's UpdateDownwardPass and UpdateSelectedDownwardPass (vtable slots 0x2C, 0x2D). Once an update per NPC this is AE 37976
*   from AE 37371, queued by Non render-safe AI (list 6, a job thread). The callers are counted by return address.
* - graph-animation: a non-actor reference's animation (FUN_1402f75a0: SE 19726 / AE 20120), the caller's thread.
* Graph place (SE 36373 / AE 37364) writes graph state, not the world transforms CS draws, so it publishes nothing. It and graph
* animation run the between-publishes check first.
*/
namespace DCLF::WriterPublish
{
	enum class Writer : std::uint8_t
	{
		GraphPlace,
		Reference3D,
		GraphAnimation,
		WorldPass,
		Projectile,
		HavokNode,
		PlayerThird,
		ActorUpdate,
		kCount
	};
	inline constexpr std::size_t kWriters = static_cast<std::size_t>(Writer::kCount);

	/** @brief CS_WRITER_OBSERVE=1: the writers' hooks publish and the sampling job compares. */
	bool Observing();

	/**
	* @brief Main thread, with DCLF's hooks, when observing: the player's third-person 3D update hook, NiAVObject::Update and the NPC
	* node pass detours.
	*/
	void Install();

	/** @brief What a mover's row is sampled from. Pointers the frame values' kept movers hold. */
	struct Target
	{
		const RE::BSGeometry* geometry = nullptr;
		const RE::NiAVObject* listedRoot = nullptr;
		bool layer = false;  // the mover has a layer row
	};

	/** @brief A mover's row as SampleItem makes it, and what the items' loop reads beside it. */
	struct Sample
	{
		BindlessPlacement row{}, layer{};
		bool previousTransform = false;  // false for a billboard leaf
		bool moving = false;             // world differs from the previous world the draw uses
		bool drawnIsWorld = false;       // the draw's previous world is the current one (LOD)
	};

	/** @brief FrameValues' sampler, set once at its construction. Reads the engine. */
	using SampleFn = void (*)(const Target&, Sample&);
	void SetSampler(SampleFn a_sample);

	/** @brief The frame values chain: a keyed mover's keys and target. */
	void Index(std::span<const void* const> a_keys, const Target& a_target);
	/** @brief The frame values chain, before the mover lets its references go. Its record goes too. */
	void Unindex(std::span<const void* const> a_keys, const RE::BSGeometry* a_geometry);
	/** @brief The frame values chain, when it drops every kept mover. */
	void Clear();

	/** @brief Any thread: SceneWriterFramework's moved event (SWF_MOVE_* writer, SWF_MOVED_KEY_* kind). */
	void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind);
	/** @brief Any thread: Havok wrote a_node's transform from its rigid body. */
	void OnHavokNode(const RE::NiAVObject* a_node);

	/** @brief The sampling job, after its plans are applied and before its items: the records written since the last job. */
	void BeginSample();
	/** @brief The sampling job, after its items: a due mover against its record. */
	void ObserveDue(const Target& a_target, bool a_mover);
	/** @brief The sampling job, after the due movers: a slice of the records whose movers were not due. */
	void ObserveIdle();
}
