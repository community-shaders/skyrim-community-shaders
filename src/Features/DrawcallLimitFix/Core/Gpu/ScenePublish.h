#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/SceneSteps.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Simulation/Publication.h"

#include <ankerl/unordered_dense.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace RE
{
	class BSGeometry;
	class BSLight;
	class NiAVObject;
	class NiNode;
}

namespace DCLF::SceneCapture
{
	struct Update;
	struct Records;
}

/**
* @brief The simulation publication's scene family: the placement rows' other half, kept from events, so the sampling job reads
* no engine memory while the engine edits the scene.
*
* A placement row has two halves. The actor and object families publish the transform half (world, previous world, bound). This
* family publishes the rest: the sun entry (the listed root's bound), the LOD fade node (its centre and LOD bits) and the forward
* sort key (the ordered or fading node's centre and the leaf's ordinal).
*
* - **The inputs are values that hooks read on the writer's thread, right after the write** (SceneValueLane.h). A hook numbers the read, logs the
*   value for the lane and takes no lock. The lane keeps the one with the highest number. Node bounds come with the actor and object families'
*   publishes (WriterPublish calls PublishBounds with the key it publishes). Fade values (current fade, LOD type, kIgnoreFade), property flags, fade
*   node and material alpha, alpha flags and a geometry's properties come with DCLF's scene updates (NoteUpdate), and with the calls below from
*   writers that have no update. Where a geometry sorts (ordered node, the fade nodes on its chain, its ordinals) the lane finds in the
*   scene tree.
* - **The structure's questions** (ChainFactsOf, OnChainOf, GateFactsOf) are answered by the scene tree's newest version (SceneTreeLane.h).
* - **Read at the attach.** Every in-world attach reads the values of the objects it brings, on the attaching thread right after the engine's attach
*   (NoteAttached), and they reach the lane with the attach's message. A write hook knows which objects a key names from the tree's newest version and
*   from the attaches of its own thread. It can miss an object that another thread attaches meanwhile: the lane finds such a one by the numbers, and
*   the main thread reads it at its next cut.
* - **Let go after the detach.** A detach only sends two messages (NoteDetaching, NoteDetached). The lane takes the subtree apart later. Until
*   then its objects answer with the values they left with. Attaches and detaches are numbered, so one that comes late never undoes a newer one.
* - **The lane, off the main thread,** is the only one that writes the values (SceneWrites.h) and the copies that the tables share (SceneValues.h).
* - **The sampling job's cut** (SendCut). The main thread sends it once it has adopted the job's plans, and goes on without waiting. The lane then
*   makes the job's table: first the tree takes every message sent, then the values take every one logged before the cut. So a job finds each
*   object its plans name in its table. A write that comes before the lane gets to it may be in it too. The job is called with the table
*   (Promised): it is not dispatched before.
* - **Free** (CS_SIM_SNAPSHOT=free, the default): the job composes each row's other half from its table, and takes placements, palettes, shading
*   inputs and fade root bounds from it too. It reads nothing that changes under it, and nothing else of the scene but the tree.
* - **What is due.** A table lists what changed since the one before: the placements that were written, and the rows whose other half would
*   come out differently. For the second the lane composes the kept set, which the job hands over (Keep), again when a value changes (a burst of
*   writes makes a pass every 0.25 ms at most; a wake is posted for the gap's end).
* - **Observe**: the sampling job reads live as before and compares with the job's table, counting by field and naming examples.
* - **Lights** (Light Limit Fix): the shadow scene node's lights, kept from SceneWriterFramework's light queue calls (add and remove, on the
*   calling thread) and refreshed by the publishes of the keys their writers move them under, the hidden bit's scene updates and each
*   light's own world update (a flicker). The main thread keeps them (SceneLightLane.h), for it reads them right after the seal.
*/
namespace DCLF::ScenePublish
{
	/** @brief The row's other half: sunEntry, lodFadeNode and forwardSort, in the row's order. */
	inline constexpr std::size_t kHalfFloats = 12;
	static_assert(offsetof(BindlessPlacement, forwardSort) + 16 == sizeof(BindlessPlacement) && offsetof(BindlessPlacement, sunEntry) + kHalfFloats * 4 == sizeof(BindlessPlacement));

	/** @brief One kept geometry's published other half. */
	struct OtherHalf
	{
		float half[kHalfFloats];  // as the row holds it from sunEntry on
		float layerFade[4];       // the layer property's fade node, for a geometry with a layer row (WriteLayer)
	};

	/** @brief A geometry FrameValues keeps: its listed root gives the sun entry. */
	struct Entry
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiPointer<RE::NiAVObject> listedRoot;
		bool layer = false;
	};

	/** @brief A kept geometry's key: the geometry and its listed root. A geometry can be kept twice, as a mover and as a root's dependent. */
	using EntryKey = std::pair<const void*, const void*>;
	struct EntryKeyHash
	{
		using is_avalanching = void;
		std::uint64_t operator()(const EntryKey& a_key) const noexcept
		{
			return ankerl::unordered_dense::hash<std::uint64_t>{}(reinterpret_cast<std::uintptr_t>(a_key.first) ^
																	(reinterpret_cast<std::uintptr_t>(a_key.second) * 0x9E3779B97F4A7C15ull));
		}
	};

	/** @brief FrameValues' kept geometries at one plan. Immutable once handed over. */
	struct Kept
	{
		std::vector<Entry> entries;  // a geometry may be there twice with the same listed root: the first one stands
		std::uint64_t version = 0;
		std::uint64_t buildNs = 0;     // the sampling job's time to make it
		Kept() = default;
		Kept(const Kept&) = delete;
		Kept& operator=(const Kept&) = delete;
		/** @brief The engine references go to the retire lane's engine side. */
		~Kept();
	};

	/**
	* @brief A scene light's values as its writers left them: what Light Limit Fix reads of it. The LOD dimmer is not here: the main thread
	* writes it once a drawn frame (BSLight::CullAndFade), and Light Limit Fix reads it there.
	*/
	struct LightRecord
	{
		float position[3];  // the NiLight's world translation
		float radius;       // NiLight radius.x
		float fade;         // NiLight fade
		float diffuse[3];   // NiLight diffuse
		bool hidden;        // the NiLight's kHidden
		bool mainOwned;     // its reference is the player or a projectile: the main thread writes it between seals
		bool operator==(const LightRecord&) const = default;
	};

	/** @brief Whether the main thread writes what a_reference, of form type a_type, owns: the player's parts and the projectiles. */
	bool MainOwner(const void* a_reference, RE::FormType a_type);

	/** @brief What the mirror knows of an object. */
	enum class ChainState : std::uint8_t
	{
		Known,
		OutOfWorld,  // it left the world, or came into it after the asker's table: it draws nothing. Its owner is the one it left with
		Unknown,     // never seen: a hook coverage gap (or the family does not publish)
		Pending      // its attach isn't in the tree yet, or a placement was seeded before the engine's world update wrote its place
	};

	/** @brief An in-world geometry's transform half as its writers left it: what SampleListed reads with no actor or object record. */
	struct Placement
	{
		float transform[28]{};           // BindlessPlacement's world, previousWorld and bound
		bool previousTransform = false;  // false for a billboard leaf
		bool moving = false;             // world differs from the previous world the draw uses
		bool drawnIsWorld = false;       // the draw's previous world is the current one (LOD)
		// A skin's palette rows (WriterPublish::SamplePaletteRows), for one no actor record carries (a book's pages, an NPC's written
		// skins). Null without a skin.
		std::shared_ptr<const std::vector<std::array<float, 4>>> palette;
		std::uint64_t write = 0;  // tells this write from the geometry's others (SampledWrite)
	};

	struct SceneValues;

	/**
	* @brief The scene's values as of one cut, for one sampling job. It doesn't change, so any of the job's threads may read it. A value that it
	* lacks is OutOfWorld when the object is out of the world or came after the cut, else Unknown.
	*/
	struct SceneTable
	{
		std::shared_ptr<const SceneValues> values;
		// Since the table numbered one lower. The move keys (geometry and listed root) of the kept rows whose other half changed, and the
		// geometries whose placement was written.
		std::shared_ptr<const std::vector<const void*>> changed, placed;
		std::uint64_t number = 0;
		std::uint64_t floor = 0;  // every attach numbered below it is in it

		/** @brief A row's other half, nothing to use unless Known. OutOfWorld: its geometry or its listed root is. a_layer: for a geometry with a layer row. */
		ChainState Compose(const void* a_geometry, const void* a_listedRoot, bool a_layer, OtherHalf& a_out) const;
		/** @brief What Compose found missing, for a log. */
		std::string ExplainCompose(const void* a_geometry, const void* a_listedRoot) const;
		/** @brief What BoundOf found missing, for a log. */
		std::string ExplainBound(const void* a_node) const;
		/** @brief Why a_object has no value. */
		ChainState Missing(const void* a_object) const;
		/**
		* @brief a_geometry's placement, taken in a write hook: seeded at its in-world attach and taken again whenever a writer publishes one of
		* its move keys (PublishBounds). Pending: seeded before the world update wrote its place, and not written since. Null in a_out unless Known.
		*/
		ChainState PlacementOf(const void* a_geometry, const Placement*& a_out) const;
		/**
		* @brief A property's shading inputs, taken in its write hooks and at its in-world attach. A Sky colour it points at gives that
		* colour's value. a_geometry is the property's: one that left the world makes it OutOfWorld.
		*/
		ChainState ShadingOf(const void* a_property, const void* a_geometry, LightingShadingInputs& a_out) const;
		/** @brief A watched node's world bound (centre, radius), taken at its watch and at each writer's publish (PublishBounds). */
		ChainState BoundOf(const void* a_node, float (&a_out)[4]) const;
	};

	/** @brief The scene family's part of a step. */
	struct SceneStep
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Scene;
		// The shadow scene node's lights as of the seal, by BSLight (a key): those queued for its lists and not queued for removal.
		using Lights = ankerl::unordered_dense::map<const void*, LightRecord>;
		std::shared_ptr<const Lights> lights;  // null before the first seal
	};

	/** @brief At plugin load, after Simulation::Publication::Install: registers the family when it publishes. */
	void InstallScene();

	/** @brief The family publishes (observe or read with scene). Any thread. */
	bool Publishing() noexcept;

	/**
	* @brief The main thread, when it has adopted what a sampling job's plans name: the job's table, which the lane makes. Never waits. Null when
	* the family doesn't publish.
	*/
	std::shared_ptr<const Promised<SceneTable>> SendCut();

	/** @brief The sampling job: FrameValues' kept set changed. */
	void Keep(std::shared_ptr<const Kept> a_kept);

	/** @brief An object's chain as its last in-world attach or edit left it: CS's copy, read with no engine access. */
	struct ChainFacts
	{
		const void* owner = nullptr;                  // the nearest reference on the chain, the object's own included (a key)
		RE::FormType ownerType = RE::FormType::None;  // its form type
		RE::FormID ownerID = 0;                       // its form ID
		std::vector<const void*> keys;                // the move keys its writers publish under: itself, the references on its chain (or
		                                              // every node above it when there is none) and its nearest ordered node
	};

	/**
	* @brief Any thread: a_object's chain facts. One out of the world answers to itself and to the owner it left with.
	*/
	ChainState ChainFactsOf(const void* a_object, ChainFacts& a_out);

	/** @brief Any thread: whether a_node is a_geometry or on its chain (a_under). An object out of the world is under nothing. */
	ChainState OnChainOf(const void* a_geometry, const void* a_node, bool& a_under);

	/**
	* @brief Any thread: one more for every edit that can change GateFactsOf's answers. Read it before them: answers that are kept under it are
	* then never older than it.
	*/
	std::uint64_t GatesVersion();

	/** @brief A node on an object's chain that the portal culls act on, read on the editing thread at its attach or edit. */
	struct GateNode
	{
		enum class Kind : std::uint8_t
		{
			Room,       // BSMultiBoundRoom
			Shared,     // BSPortalSharedNode
			MultiBound  // BSMultiBoundNode (the exact class)
		};
		const void* node = nullptr;     // a key, never followed
		Kind kind = Kind::Room;
		std::uint8_t cullingMode = 0;   // a room's or multibound node's BSCPCullingType
		bool shape = false;             // a multibound node with a multibound shape and without kAlwaysDraw
	};

	/** @brief a_node's kind if the portal culls act on it. By its vtable, which tells the exact class. Any thread. */
	std::optional<GateNode::Kind> GateKindOf(const RE::NiAVObject& a_node);

	/** @brief What an in-world attach reads of one node, beside the capture's records (LoadedCheck). */
	struct SeedNode
	{
		float bound[4]{};  // worldBound centre and radius
		std::uint8_t lodType = 0;
		bool ignoreFade = false;
		std::uint8_t gate = 0;  // 0 for none, else 1 + GateNode::Kind
		std::uint8_t cullingMode = 0;
		bool shape = false;
	};
	/** @brief Where a_node is alive and holds still. */
	SeedNode ReadSeedNode(const RE::NiAVObject& a_node);

	/** @brief An object's chain as the portal culls see it, as its last in-world attach or edit left it: CS's copy, read with no engine access. */
	struct GateFacts
	{
		std::vector<const void*> chain;  // the object, then its parents, nearest first, up to the top (cut at Engine::kMaxParentDepth parents)
		std::vector<GateNode> gates;     // the rooms, portal shared nodes and multibound nodes on chain, nearest first
	};

	/**
	* @brief Any thread: a_object's chain and gates. OutOfWorld: the chain is a_object alone, with no gates. Pending: none, and the answer is to be
	* asked for again.
	*/
	ChainState GateFactsOf(const void* a_object, GateFacts& a_out);

	/** @brief The table when the family reads, else null. */
	const SceneTable* Read(const std::shared_ptr<const SceneTable>& a_table);
	/** @brief The table when the family observes, else null. */
	const SceneTable* Observed(const std::shared_ptr<const SceneTable>& a_table);
	/** @brief Diagnostics, the main thread: the newest table, or null. */
	std::shared_ptr<const SceneTable> NewestTable();

	/** @brief The kind of row a read was for. */
	enum class ReadKind : std::uint8_t
	{
		Mover,
		Written,  // a written or settling item
		Root      // a root's dependent
	};

	/** @brief Free: a row's other half was composed (a_composed), or a value was missing. Any thread. */
	void NoteRead(bool a_composed, ReadKind a_kind) noexcept;

	/** @brief Where an observed row was sampled. */
	enum class Site : std::uint8_t
	{
		Item,  // SampleListed: a mover, written or settling item
		Root   // SampleRoots: a root's dependent (sun entry and fade nodes only)
	};

	/**
	* @brief Observe mode, the sampling job: a row's live other half against its record in a_table. a_half is the row from sunEntry on
	* (for Site::Root only the sun entry and fade node are compared), a_layerFade the layer's fade node or null. a_mainOnly: the job is a
	* main-only pass's.
	*/
	void Observe(const SceneTable* a_table, Site a_site, const RE::BSGeometry& a_geometry, const void* a_listedRoot, const float* a_half,
		const float* a_layerFade, bool a_mainOnly);

	/**
	* @brief Observe mode, main thread: Light Limit Fix's capture took a_light (a BSLight with its NiLight) live. Compares it with the newest
	* step's light record, counting by field and by the light's owner (the player, another actor, another reference, none).
	*/
	void ObserveLight(const RE::BSLight& a_light);

	/**
	* @brief Free, main thread: a_light's values from the newest step's record, for Light Limit Fix's capture. False for a light the main
	* thread writes (the player's, a projectile's), which is read live, and for a light the step has no record of (added after the seal).
	*/
	bool ReadLight(const RE::BSLight& a_light, LightRecord& a_out);

	/**
	* @brief Any thread, right after the write: a fade node's current fade, LOD type or kIgnoreFade may have changed. Takes those values now,
	* on the writer's thread.
	*/
	void NoteFade(const void* a_fadeNode);

	/**
	* @brief Any thread, at DCLF's scene update a_update (SceneTracker::PushUpdate), after the write: what its fields name is read again (fade
	* values, property flags, fade node and material alpha, alpha flags, a geometry's properties).
	*/
	void NoteUpdate(const SceneCapture::Update& a_update);

	/**
	* @brief A particle system's update after it wrote (ParticleSnapshots' capture): the bounds above it change. Inside the Particles job
	* the keys wait for the job's end (SWF_HOOK_PARTICLES_JOB), when every system and the bounds above it are written; outside it they
	* publish now.
	*/
	void NoteParticleSystem(const RE::NiAVObject* a_system);

	/** @brief With the scene events (SceneWriterFramework elected): the family's SWF call events when it publishes. */
	void SubscribeWriters();

	/** @brief Any thread, after a material controller wrote a Lighting property's material alpha (WriterPublish). */
	void NoteMaterialAlpha(const RE::BSShaderProperty& a_property);

	/**
	* @brief Any thread, after a writer moved a_key (WriterPublish's actor and object publishes, on the writer's thread): the bounds of the
	* watched nodes that answer to a_key (listed roots, fade and ordered nodes) are taken now, and so are the placements of the in-world
	* geometries that answer to it.
	*/
	void PublishBounds(const void* a_key);

	/**
	* @brief Any thread, right after an update of a_node's subtree (NiAVObject::Update's POST, on the writer's thread): the bounds and
	* placements under a_node are taken now, whatever key they answer to.
	*/
	void PublishPlacementsUnder(const void* a_node);

	/** @brief Sets the transform half's sampler (FrameValues' SampleTransformPublished), once at its construction. */
	using PlacementSampler = bool (*)(const RE::BSGeometry&, BindlessPlacement& a_row, bool& a_moving, bool& a_drawnIsWorld);
	void SetPlacementSampler(PlacementSampler a_sample);

	/**
	* @brief In a write hook, after a property's shading inputs changed (its LOD fades or alpha, flags, material, material alpha,
	* emissive colour or multiplier): they are read now. Call before the change is queued, so a sample that the queue
	* starts finds them.
	*/
	void PublishShading(const RE::BSShaderProperty* a_property);

	/** @brief In Sky::SetColor's hook: a_colour, which emissive colours may point at, now holds its value. */
	void PublishSkyColour(const RE::NiColor* a_colour);

	/**
	* @brief Any thread, right after the engine attached a_child under a_parent. In the world, the values of the objects it brings are
	* read on this thread, and the scene tree gets the message with them.
	* a_ticket: the attach's number (SceneCapture::NextSequence), taken under an open SequenceHold before a_inWorld was read.
	* a_captured: the attach's capture of a_child, taken under a_ticket, and a_slot the child's in its parent then. Null for none: the subtree
	* is then walked again.
	*/
	void NoteAttached(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld, std::uint64_t a_ticket,
		const std::shared_ptr<SceneCapture::Records>& a_captured, std::uint32_t a_slot);

	/**
	* @brief Once: a_captured is the world root's own capture, which an open SequenceHold spans. What hangs under it without an attach of its own,
	* and the fade node that properties without one name, come with it.
	*/
	void NoteWorldRoot(const RE::NiAVObject& a_root, const std::shared_ptr<SceneCapture::Records>& a_captured);

	/** @brief Any thread, right before the engine detaches a_child from a_parent. The cost does not depend on the subtree's size. */
	void NoteDetaching(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld);

	/** @brief Right after the engine detached a_child from a_parent, on the same thread. The caller holds a_child. */
	void NoteDetached(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent);

	/** @brief Right after the engine gave a_node another world bound, on the same thread. */
	void NoteBound(const RE::NiAVObject& a_node);

	/** @brief Right after the engine moved children of a_node to other slots, on the same thread. */
	void NoteSlots(const RE::NiNode& a_node);

	/**
	* @brief Any thread, at a portal graph's always-render list write (AlwaysRender, on the writer's thread): a_root entered the lists
	* (a_listed) or left the last of them. A parentless root's entry is an in-world attach of its subtree, and its exit takes it out of the
	* world. A root with a parent follows its child edits.
	*/
	void NoteAlwaysRender(const RE::NiAVObject& a_root, bool a_listed);

	/** @brief Any thread: an in-world attach or detach while an update's copy group ran (the members' live structure reads could see it). */
	void NoteGroupEdit(bool a_mainThread) noexcept;

	/** @brief Any thread, right after a writer with no event wrote a_niLight (its maker, TESObjectLIGH::GenDynamic): its values are read again. */
	void NoteLightWritten(const void* a_niLight);

	/** @brief The [SimPub] scene part. */
	std::string Stats();
}
