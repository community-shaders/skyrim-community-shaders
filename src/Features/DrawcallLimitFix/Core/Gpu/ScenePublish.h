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
* - **The inputs are records, written by the events on the writer's thread.** Node bounds come from the actor and object families'
*   publishes (WriterPublish calls PublishBounds with the key it publishes). Fade values (current fade, LOD type, kIgnoreFade) come
*   from DCLF's scene events (the values each SceneTracker update carries, and NoteFade from writers with no update). Property flags,
*   fade node and material alpha, alpha flags and a geometry's properties come from the same updates. The structure (ordered node,
*   the fade node on the chain, the ordinals) is computed on the editing thread at each in-world attach (NoteAttached).
* - **The kept set.** FrameValues' sampling job hands its kept geometries (movers and the roots' dependents, with their listed roots)
*   to Keep whenever its plans change the set. Before it does, the geometries new to the set take the records their attach seeded
*   (SeedKept), with no engine read.
* - **Seeded at the attach.** Every in-world attach seeds the records and structure of the geometries it brings, on the attaching thread
*   right after the engine's attach (NoteAttached). Nothing else seeds: a kept entry with a record
*   missing (attached before the publication ran) composes nothing and its row is read live, until an attach seeds it. A row whose step
*   has no entry yet is composed from the records at its sample (ComposeNow).
* - **Let go after the detach.** An in-world detach only marks its root and queues it (NoteDetaching). The composer's lane takes the
*   subtree's records and structures out of the index later, in slices (SceneIndex::LeaveSlice). Until then they answer with the values
*   the subtree left with. Attaches and detaches are numbered, so one that comes late never undoes a newer one.
* - **The composer, off the main thread.** A lane on the workers owns the composed values. A changed record wakes it, and it composes the
*   entries reading that record again from the records (a burst of writes makes a pass every 0.1 ms at most; a wake is posted for the gap's
*   end). A newer kept set is installed there too.
* - **The seal and the takes send a cut** and return a step whose table is not made yet, so the main thread neither composes nor waits. The
*   lane makes the tables in the order of their cuts. A seal's holds every write before its cut. A write that comes before the lane gets
*   to it may be in it too, since the records hold the newest values only. Between seals a take's table adds the player's and projectiles'
*   entries (written on the main thread between seals) and the entries under a fade node whose fade changed, as an overlay.
* - **The sampling job is called with the table** (WhenMade): it is not dispatched before.
* - **Free** (CS_SIM_SNAPSHOT=free, the default): FrameValues' sampling takes a kept geometry's other half from the job's table. A geometry
*   with no record is read live and counted. A new table makes the rows whose record changed due.
* - **Observe**: the sampling job reads live as before and compares with the job's table, counting by field and naming examples.
* - **Lights** (Light Limit Fix): the shadow scene node's lights, kept from SceneWriterFramework's light queue calls (add and remove, on the
*   calling thread) and refreshed by the publishes of the keys their writers move them under, the hidden bit's scene updates and each
*   light's own world update (a flicker). The seal copies them when one changed, for the main thread reads them at once.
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
		std::vector<Entry> entries;
		ankerl::unordered_dense::map<EntryKey, std::uint32_t, EntryKeyHash> at;  // (geometry, listed root) -> its entry
		std::uint64_t version = 0;
		std::uint32_t duplicates = 0;  // a geometry kept twice under the same listed root: its first entry stands
		std::uint64_t buildNs = 0;     // the sampling job's time to make it and adopt its new entries' records
		std::uint32_t seeded = 0;      // entries new to this set that took the records their attach seeded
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
	};

	/** @brief The rows' other halves at one cut. Reached through WhenMade alone. */
	struct SceneTable
	{
		std::shared_ptr<const Kept> kept;
		std::shared_ptr<const std::vector<OtherHalf>> values;  // by entry of kept, as of the seal
		// The move keys of the records that changed since `after` (geometries and listed roots).
		std::shared_ptr<const std::vector<const void*>> changed;
		using MainValues = ankerl::unordered_dense::map<std::uint32_t, OtherHalf>;  // by entry
		std::shared_ptr<const MainValues> mainValues;  // entries composed again at a take that differ from the seal's, as of the last take
		std::uint64_t version = 0;  // one more for every table made
		std::uint64_t after = 0;    // the version this table was compared with

		/** @brief a_geometry's record when it was kept under a_listedRoot, or null. */
		const OtherHalf* Find(const void* a_geometry, const void* a_listedRoot) const;
	};

	/** @brief The scene family's part of a step. */
	struct SceneStep
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Scene;
		// The shadow scene node's lights as of the seal, by BSLight (a key): those queued for its lists and not queued for removal.
		using Lights = ankerl::unordered_dense::map<const void*, LightRecord>;
		std::shared_ptr<const Lights> lights;  // null before the first seal
		Promised<SceneTable> table;            // null before the first seal's
	};

	/** @brief At plugin load, after Simulation::Publication::Install: registers the family when it publishes. */
	void InstallScene();

	/** @brief The family publishes (observe or read with scene). Any thread. */
	bool Publishing() noexcept;

	/**
	* @brief The sampling job, before Keep: a_kept's entries that the last kept set did not hold take the records their in-world attach
	* seeded (stamped with the set, so a prune keeps them). Reads no engine memory; an entry with a record missing takes none.
	*/
	void SeedKept(Kept& a_kept);
	/** @brief The sampling job: FrameValues' kept set changed. */
	void Keep(std::shared_ptr<const Kept> a_kept);

	/**
	* @brief Free and observe, any thread: a_geometry's other half under a_listedRoot composed now from the records its in-world attach seeded
	* (the newest values, not a step's). For a row whose step has no entry yet, so its first sample reads no engine. False when a record is
	* missing (or the records are not seeded at attaches).
	*/
	bool ComposeNow(const RE::BSGeometry& a_geometry, const void* a_listedRoot, bool a_layer, OtherHalf& a_out);
	/** @brief For a logged miss: which of a_geometry's records ComposeNow lacks (its structure, geometry, listed root, property, fade node or alpha). */
	std::string ExplainCompose(const void* a_geometry, const void* a_listedRoot);

	/** @brief An object's chain as its last in-world attach or edit left it: CS's copy, read with no engine access. */
	struct ChainFacts
	{
		const void* owner = nullptr;                  // the nearest reference on the chain, the object's own included (a key)
		RE::FormType ownerType = RE::FormType::None;  // its form type
		RE::FormID ownerID = 0;                       // its form ID
		std::vector<const void*> keys;                // the move keys its writers publish under: itself, the references on its chain (or
		                                              // every node above it when there is none) and its nearest ordered node
	};

	/** @brief What the mirror knows of an object's chain. */
	enum class ChainState : std::uint8_t
	{
		Known,       // its structure or bound record
		OutOfWorld,  // an in-world detach took it out recently and nothing brought it back: its owner as it left, keyed by itself and it
		Unknown,     // never seeded: a write hook coverage gap (or the family does not publish)
		Pending      // a placement seeded at its attach before the engine's world update wrote its place: none yet (PlacementOf, PaletteOf)
	};

	/**
	* @brief Any thread: a_object's chain facts, from its structure (a watched geometry) or its bound record (a watched node, such as a
	* listed root). An object out of the world keeps the owner it left with.
	*/
	ChainState ChainFactsOf(const void* a_object, ChainFacts& a_out);

	/** @brief Any thread: whether a_node is on watched geometry a_geometry's chain (a_under). An object out of the world is under nothing. */
	ChainState OnChainOf(const void* a_geometry, const void* a_node, bool& a_under);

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

	/** @brief What an in-world attach reads of one node for the index, beside the capture's records (LoadedCheck). */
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
	* @brief Any thread: a_object's chain and gates, from its structure (a geometry) or from the structure of a geometry under it (a node, such as
	* a fade root). Known; OutOfWorld when a detach took it out (the chain is a_object alone, with no gates); or Unknown (no geometry under it
	* was seeded, or the family does not publish).
	*/
	ChainState GateFactsOf(const void* a_object, GateFacts& a_out);

	using TableReader = Promised<SceneTable>::Reader;
	/**
	* @brief Any thread: a_reader is called with the step's table once the lane made it: here when it has, else on the lane. Here with null when
	* the step has none (the family does not publish). It must only dispatch.
	*/
	void WhenMade(const Simulation::Publication::Step* a_step, TableReader a_reader);

	/** @brief The table when the family reads, else null. */
	const SceneTable* Read(const std::shared_ptr<const SceneTable>& a_table);
	/** @brief The table when the family observes, else null. */
	const SceneTable* Observed(const std::shared_ptr<const SceneTable>& a_table);

	/**
	* @brief With dclf.detach_check: the scene index compared with the one its walking handlers feed, and each with maps made again from its
	* structures. Logs the result, differences as an error. Any thread; scene edits wait for it.
	*/
	void CheckIndex(std::string_view a_why);

	/** @brief The kind of row a read was for. */
	enum class ReadKind : std::uint8_t
	{
		Mover,
		Written,  // a written or settling item
		Root      // a root's dependent
	};

	/** @brief Free: a row's other half came from a record (a_record) or was read live (no record). Any thread. */
	void NoteRead(bool a_record, ReadKind a_kind) noexcept;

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
	* on the writer's thread, into the node's record when the family watches it; the next take composes its entries again.
	*/
	void NoteFade(const void* a_fadeNode);

	/**
	* @brief Any thread, at DCLF's scene update a_update (SceneTracker::PushUpdate): the values it carries, captured after the write, go
	* into the records the family watches (fade values, property flags, fade node and material alpha, alpha flags, a geometry's properties).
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

	/** @brief Any thread, at a material controller's publish (WriterPublish): a Lighting property's material alpha after the controller wrote it. */
	void NoteMaterialAlpha(const void* a_property, float a_alpha);

	/**
	* @brief Any thread, after a writer moved a_key (WriterPublish's actor and object publishes, on the writer's thread): the bounds of the
	* watched nodes that answer to a_key (listed roots, fade and ordered nodes) are taken now, and so are the placements of the in-world
	* geometries whose move keys hold a_key.
	*/
	void PublishBounds(const void* a_key);

	/**
	* @brief Any thread, right after an update of a_node's subtree (NiAVObject::Update's POST, on the writer's thread): the placements of the
	* watched geometries under a_node are taken now. An object attached under an actor (a held tool) moves with its update but answers to
	* the actor's key only.
	*/
	void PublishPlacementsUnder(const void* a_node);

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
	};

	/** @brief Sets the transform half's sampler (FrameValues' SampleTransformPublished), once at its construction. */
	using PlacementSampler = bool (*)(const RE::BSGeometry&, BindlessPlacement& a_row, bool& a_moving, bool& a_drawnIsWorld);
	void SetPlacementSampler(PlacementSampler a_sample);

	/**
	* @brief Any thread: a_geometry's placement, taken in a write hook: seeded at its in-world attach and taken again whenever a writer
	* publishes one of its move keys (PublishBounds). Read a second time with no publish between, it has settled: not moving, its previous
	* world its world, as the engine's next update leaves it. A skin carries its palette, taken with it. Known, OutOfWorld
	* (a detach took it out: it draws nothing), Pending (seeded before the world update wrote its place: the next take in a write hook
	* makes it Known), or Unknown.
	*/
	ChainState PlacementOf(const void* a_geometry, Placement& a_out);

	/**
	* @brief Any thread: a_geometry's placement palette (Placement::palette) into a_out, without reading its placement: null when its
	* placement has none. Known, OutOfWorld (a detach took it out: it draws nothing), Pending or Unknown, as PlacementOf.
	*/
	ChainState PaletteOf(const void* a_geometry, std::shared_ptr<const std::vector<std::array<float, 4>>>& a_out);

	/**
	* @brief In a write hook, after a property's shading inputs changed (its LOD fades or alpha, flags, material, material alpha,
	* emissive colour or multiplier): its record takes them now. Call before the change is queued, so a sample that the queue
	* starts finds them. Nothing for a property the family doesn't watch.
	*/
	void PublishShading(const RE::BSShaderProperty* a_property);

	/**
	* @brief Any thread: a watched node's world bound (centre, radius), taken at its watch and at each writer's publish (PublishBounds).
	* Known; OutOfWorld when there is none and the node left the world, so it draws nothing; or Unknown.
	*/
	ChainState BoundOf(const void* a_node, float (&a_out)[4]);

	/** @brief In Sky::SetColor's hook: a_colour, which emissive colours may point at, now holds its value. */
	void PublishSkyColour(const RE::NiColor* a_colour);

	/**
	* @brief Any thread: a property's shading inputs, taken in its write hooks and at its in-world attach. A Sky colour it points
	* at gives its newest value. Known; OutOfWorld when there are none and a_geometry (its geometry) left the world, so it draws nothing;
	* or Unknown.
	*/
	ChainState ShadingOf(const void* a_property, const void* a_geometry, LightingShadingInputs& a_out);

	/**
	* @brief Any thread, right after the engine attached a_child under a_parent. In the world, the geometries under it get their records and
	* structure (their ordered node, the fade nodes on their chain, their ordinals, the portal gates on it), read on this thread. Then the
	* main cull input's structure note runs again for a_parent, so a judge that read the old gates during this edit judges again.
	* a_ticket: the attach's number (SceneCapture::NextSequence), taken under an open SequenceHold before a_inWorld was read.
	* a_captured: the attach's capture of a_child, taken under a_ticket, and a_slot the child's in its parent then. Null for none: the subtree
	* is then walked again.
	*/
	void NoteAttached(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld, std::uint64_t a_ticket,
		const std::shared_ptr<SceneCapture::Records>& a_captured, std::uint32_t a_slot);

	/** @brief Any thread, right before the engine detaches a_child from a_parent. The cost does not depend on the subtree's size. */
	void NoteDetaching(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld);

	/** @brief With the scene tree on: right after the engine detached a_child from a_parent, on the same thread. The caller holds a_child. */
	void NoteDetached(const RE::NiAVObject& a_child, const RE::NiAVObject& a_parent);

	/**
	* @brief Any thread, at a portal graph's always-render list write (AlwaysRender, on the writer's thread): a_root entered the lists
	* (a_listed) or left the last of them. A parentless root's entry seeds its subtree as an in-world attach does, so its bound record and
	* its keys exist and its writers' publishes refresh them, and its exit takes it out of the world. A root with a parent follows its child
	* edits.
	*/
	void NoteAlwaysRender(const RE::NiAVObject& a_root, bool a_listed);

	/** @brief Any thread: an in-world attach or detach while an update's copy group ran (the members' live structure reads could see it). */
	void NoteGroupEdit(bool a_mainThread) noexcept;

	/** @brief Any thread, right after a writer with no event wrote a_niLight (its maker, TESObjectLIGH::GenDynamic): its records are read again. */
	void NoteLightWritten(const void* a_niLight);

	/** @brief The [SimPub] scene part. */
	std::string Stats();
}
