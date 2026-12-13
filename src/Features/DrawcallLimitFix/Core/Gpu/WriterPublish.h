#pragma once

#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Simulation/Publication.h"

#include <ankerl/unordered_dense.h>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace RE
{
	class Actor;
	class BSGeometry;
	class BSShaderMaterial;
	class BSShaderProperty;
	class NiAVObject;
}

/**
* @brief Writers publish what they moved: the actor and object families of the simulation publication (further down), and a diagnostic.
*
* The diagnostic (CS_WRITER_OBSERVE=1, off by default; its own hooks are not written without it). At the end of each engine writer CS hooks, the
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
		bool rows = true;    // the actor family samples its row and palette; false for a surface only (a skin slot FrameValues does not list)
		RE::FormID actorID = 0;  // the actor that owns the geometry (the actor family publishes it), 0 for none
		// The skin as the plan captured it, which the actor's publish compares with the skin it reads (null and 0 without a skin).
		const void* skinPartition = nullptr;
		std::uint32_t boneRows = 0;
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

	/**
	* @brief FrameValues' transform half sampler, set once at its construction: a_row's world, previousWorld and bound, as SampleRow
	* writes them, and the flags. Returns previousTransform. Reads the engine.
	*/
	using TransformFn = bool (*)(const RE::BSGeometry&, BindlessPlacement& a_row, bool& a_moving, bool& a_drawnIsWorld);
	void SetTransformSampler(TransformFn a_sample);

	/** @brief The frame values chain: a keyed mover's keys and target. Returns the index generation the keys are in. */
	std::uint64_t Index(std::span<const void* const> a_keys, const Target& a_target);
	/**
	* @brief Before a source lets its references go: one target of a_geometry under each key, the one with a_rows when there are
	* several. Once no source keys the geometry, its records go too and the actor and object families drop it at their next seal.
	*/
	void Unindex(std::span<const void* const> a_keys, const RE::BSGeometry* a_geometry, bool a_rows = true);
	/** @brief The frame values chain, when it drops every kept mover. */
	void Clear();
	/** @brief Steps at every Clear: keys indexed under an older generation are gone. Any thread. */
	std::uint64_t IndexGeneration();

	/** @brief Any thread: SceneWriterFramework's moved event (SWF_MOVE_* writer, SWF_MOVED_KEY_* kind). */
	void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind);
	/** @brief Any thread, after the write: a DCLF feature's writer moved what a_key names (the object family). */
	void OnReservedMove(const void* a_key);
	/** @brief Any thread: Havok wrote a_node's transform from its rigid body (the object family and the diagnostic). */
	void OnHavokNode(const RE::NiAVObject* a_node);

	/** @brief The sampling job, after its plans are applied and before its items: the records written since the last job. */
	void BeginSample();
	/** @brief The sampling job, after its items: a due mover against its record. */
	void ObserveDue(const Target& a_target, bool a_mover);
	/** @brief The sampling job, after the due movers: a slice of the records whose movers were not due. */
	void ObserveIdle();

	// ---- The actor family of the simulation publication ----
	//
	// Each NPC publishes at the end of its per-actor world pass job (Non render-safe AI's body, SE 40367 / AE 41381, which also runs a
	// ridden mount's), the player at the end of its 3D update (SE 39446 / AE 40522, which also runs its mount's), and an actor whose
	// root another caller updated (NiAVObject::Update on its 3D root) or whose geometry FrameValues starts drawing is republished at
	// the sync point, on the main thread. A record holds, for each geometry FrameValues draws of the actor, the placement row's transform
	// half (world, previous world, bound) and the skin palette CS computes from the bone world transforms (as the engine's
	// UpdateSkinInstance does, AE 0x140e4ff90). Geometries are keys only: readers never follow them.

	/** @brief What published an actor record. */
	enum class ActorSource : std::uint8_t
	{
		ActorJob,   // the per-actor world pass job (a job thread; the main thread for the player's mount)
		Player3D,   // the player's 3D update
		Republish,  // the sync point's republish of an actor another writer updated or that has no record yet
		Foreign,    // another writer's update of the actor's 3D root, published on its thread right after it
		kCount
	};

	/** @brief An actor's values that CS's features read beside its rows: Advanced Skin's wetness and Grass Collision's distances. */
	struct ActorVitals
	{
		RE::NiPoint3 position{};
		float stamina = 0.0f;
		float staminaPermanent = 0.0f;
		float staminaTemporary = 0.0f;
		float waterHeight = 0.0f;  // the reference's own water height, read only in water
		bool dead = false;
		bool inWater = false;
	};

	/** @brief One geometry of an actor record. */
	struct ActorGeometry
	{
		const RE::BSGeometry* geometry = nullptr;  // a key
		float transform[28]{};                     // BindlessPlacement's world, previousWorld and bound
		bool previousTransform = false;            // false for a billboard leaf
		bool moving = false;                       // world differs from the previous world the draw uses
		bool drawnIsWorld = false;                 // the draw's previous world is the current one (LOD)
		std::uint32_t paletteAt = 0;               // the first palette row in ActorRecord::palette
		std::uint32_t paletteRows = 0;             // 3 a bone; 0 without a skin
		const void* skinPartition = nullptr;       // the skin's partition when sampled, a key
		std::uint32_t skinUnplanned = 0;           // publishes in a row that read another skin than the plan's, whose capture the first asked for
		bool bonesStale = false;                   // no palette: a skin kept from the actor's earlier 3D (its bones may be freed), or one with an unbound bone
		std::shared_ptr<const void> surface;       // the surface sampler's value (Advanced Skin's material inputs), or null
		bool rows = true;                          // false: no transform or palette was sampled (a surface only)
	};

	/** @brief An actor's published values. Immutable once published. */
	struct ActorRecord
	{
		const void* actor = nullptr;  // the actor reference, a key
		std::uint32_t formID = 0;     // the actor's form id
		std::uint64_t seq = 0;        // publish order, across all actors
		ActorSource source = ActorSource::ActorJob;
		// The rate its values step at: Main for the player and the mount the player's body runs, Lane for every other actor. Set by
		// Publish from the actor, not the thread: the main thread also republishes lane actors at the sync point.
		Simulation::Publication::Clock clock = Simulation::Publication::Clock::Lane;
		std::vector<ActorGeometry> geometries;  // by geometry address
		std::vector<std::array<float, 4>> palette;
		ActorVitals vitals;
		// Grass Collision: the actor's collision bodies' world centres and radii, in its walk's order. hasBodies is false when the
		// body sampler is off.
		std::vector<std::array<float, 4>> bodies;
		bool hasBodies = false;

		const ActorGeometry* Find(const RE::BSGeometry* a_geometry) const;
	};

	/** @brief The actor family's table in a Simulation::Publication::Step. */
	struct ActorTable
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Actors;
		using Actors = ankerl::unordered_dense::map<const void*, std::shared_ptr<const ActorRecord>>;
		using Geometries = ankerl::unordered_dense::map<const RE::BSGeometry*, const void*>;
		std::shared_ptr<const Actors> actors;          // by actor, as of the last seal
		std::shared_ptr<const Actors> main;            // by actor: the main thread's records since the last seal (the player)
		std::shared_ptr<const Geometries> geometries;  // geometry -> its actor

		/** @brief a_actor's newest record, or null. */
		const ActorRecord* Record(const void* a_actor) const;
		/** @brief a_geometry's published values and its record, or null. */
		const ActorGeometry* Find(const RE::BSGeometry* a_geometry, const ActorRecord** a_record = nullptr) const;
		/** @brief Calls a_visit(actor, newest record) for every actor, once each. */
		template <class F>
		void ForEach(F&& a_visit) const
		{
			if (actors)
				for (const auto& [actor, record] : *actors)
					if (!main || !main->contains(actor))
						a_visit(actor, *record);
			if (main)
				for (const auto& [actor, record] : *main)
					a_visit(actor, *Record(actor));
		}
	};

	/** @brief At plugin load, after Simulation::Publication::Install: the actor family's hooks. */
	void InstallActors();

	/**
	* @brief Grass Collision's sampler: an actor's collision bodies (world centre, radius) into a_out. False when it publishes none.
	* Runs where the record is made: the actor's writer thread, after the write.
	*/
	using BodiesFn = bool (*)(RE::Actor& a_actor, std::vector<std::array<float, 4>>& a_out);
	void SetBodiesSampler(BodiesFn a_sample);

	/**
	* @brief Advanced Skin's sampler: a geometry's surface record, or a_previous (the actor's last record's) when nothing it reads
	* changed. Runs where the record is made, with the geometry kept alive by its mover.
	*/
	using SurfaceFn = std::shared_ptr<const void> (*)(RE::BSGeometry& a_geometry, const std::shared_ptr<const void>& a_previous);
	void SetSurfaceSampler(SurfaceFn a_sample);

	/** @brief The actor readers outside FrameValues, for their read counters. */
	enum class ActorReader : std::uint8_t
	{
		GrassBodies,   // Grass Collision's bodies and position
		Wetness,       // Advanced Skin's wetness inputs
		SkinSurfaces,  // DCLF's skin material slots (Advanced Skin's resolve inputs)
		SkinOwners,    // Advanced Skin's owner revalidation
		kCount
	};

	/** @brief What a reader's read found. */
	enum class ReaderCheck : std::uint8_t
	{
		NoRecord,    // the actor or geometry has no record
		FromRecord,  // the value came from the record
		kCount
	};

	/** @brief A reader's count. Any thread. */
	void NoteReader(ActorReader a_reader, ReaderCheck a_check, std::uint64_t a_count = 1);
	/** @brief The step's actor table. Null without a step. */
	const ActorTable* ReadActors(const Simulation::Publication::Step* a_step);

	/**
	* @brief In a write hook, on the writer's thread, with a_geometry in the world: its skin palette from its bones' world transforms
	* now (3 float4 rows a bone), into a_out. False without skin data or bones, or with an unbound bone (a_out empty). The actor
	* family samples its skins the same way.
	*/
	bool SamplePaletteRows(const RE::BSGeometry& a_geometry, std::vector<std::array<float, 4>>& a_out);
	/** @brief The sampling job: a listed geometry's row came from a record; its palette did, or was read live (a size change). */
	void NoteActorRead(bool a_skinned, bool a_paletteFromRecord);

	// ---- The object family of the simulation publication ----
	//
	// A geometry FrameValues draws that no actor owns publishes its placement row's transform half (world, previous world, bound) and
	// flags when a writer moved it, on the writer's thread after the write:
	// - graph animation (SE 19726 / AE 20120) and the cells' world pass (the Dynamic node pass and the animated references), at their
	//   SceneWriterFramework moved events, job threads in Cell animations;
	// - reference moves (Update3DPosition, SE 19115 / AE 19517), the caller's thread; projectiles (SE 42946 / AE 44126), the main thread;
	// - DCLF features' own writers (tree wind's walk, particle systems' ordered nodes), at their move reports;
	// - Animated cell object update (SE 38143 / AE 39100, SWF_HOOK_ANIMATED_CELL_OBJECTS), at the job's end: every node Havok wrote during the job and the reference
	//   above it, so the propagation to their children is included. A Havok node write outside the job publishes at once.
	// - the animated reference roots' world updates that job queues (SE 36019 / AE 36995, SWF_HOOK_UPDATE_CELL_NODE), at each one's end:
	//   they write the subtree after the cells' world pass, so without this hook their values reach the records a step late.
	// Records are keyed by geometry; geometries are keys only, never followed by readers.

	/** @brief What published an object record. */
	enum class ObjectSource : std::uint8_t
	{
		GraphAnimation,  // SWF_MOVE_GRAPH_ANIMATION
		WorldPass,       // SWF_MOVE_SELECTIVE_UPDATE
		Reference3D,     // SWF_MOVE_REFERENCE_3D_POSITION
		Projectile,      // SWF_MOVE_PROJECTILE_3D
		HavokJob,        // Animated cell object update's end
		HavokOther,      // a Havok node write outside that job
		FeatureMove,     // a DCLF feature's writer: tree wind's walk, a particle system's ordered node (Extensions::PushReservedMove)
		GraphPlace,      // SWF_MOVE_ANIMATION_GRAPH_PLACE: the animation graph placed a reference (SE 36373 / AE 37364, list 3)
		DynamicPass,     // SWF_MOVE_SELECTIVE_UPDATE with a node key: the Dynamic node's pass, published for each of its children
		CellNode,        // SWF_HOOK_UPDATE_CELL_NODE: an animated reference root's world update, a job Animated cell object update queues
		kCount
	};

	/** @brief One geometry's published values. */
	struct ObjectRecord
	{
		float transform[28]{};           // BindlessPlacement's world, previousWorld and bound
		std::uint64_t seq = 0;           // publish order, across all objects
		bool previousTransform = false;  // false for a billboard leaf
		bool moving = false;             // world differs from the previous world the draw uses
		bool drawnIsWorld = false;       // the draw's previous world is the current one (LOD)
		ObjectSource source = ObjectSource::WorldPass;
		// The rate its values step at: Main for a main-thread write in a pass that runs no lane step, Lane otherwise (the lane's jobs,
		// and the main thread's own lane work: projectiles, the sync point).
		Simulation::Publication::Clock clock = Simulation::Publication::Clock::Lane;
	};

	/** @brief The material controllers that publish a property's controlled shading inputs, at their SWF call events' POST (slot 0x27). */
	enum class Controller : std::uint8_t
	{
		LightingFloat,   // BSLightingShaderPropertyFloatController::Update (SE 101371 / AE 108364)
		LightingColour,  // BSLightingShaderPropertyColorController::Update (SE 101405 / AE 108398)
		EffectFloat,     // BSEffectShaderPropertyFloatController::Update (SE 101422 / AE 108415)
		EffectColour,    // BSEffectShaderPropertyColorController::Update (SE 101439 / AE 108432)
		kCount
	};

	/** @brief The object family's table in a Simulation::Publication::Step. */
	struct ObjectTable
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Objects;
		using Records = ankerl::unordered_dense::map<const RE::BSGeometry*, ObjectRecord>;
		using Removed = ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint64_t>;
		std::shared_ptr<const Records> sealed;   // as of the last seal
		std::shared_ptr<const Records> main;     // the main thread's records since the last seal (projectiles)
		std::shared_ptr<const Removed> removed;  // geometries FrameValues stopped drawing since the last seal, with the order at removal
		std::uint64_t version = 0;               // one more for every table made
		std::uint64_t after = 0;                 // the version this table was made from
		std::shared_ptr<const std::vector<const RE::BSGeometry*>> changed;  // geometries whose record is new since `after`

		/** @brief a_geometry's newest record, or null. */
		const ObjectRecord* Find(const RE::BSGeometry* a_geometry) const;
		/** @brief Calls a_visit(geometry) for every geometry with a record. */
		template <class F>
		void ForEach(F&& a_visit) const
		{
			for (const auto* map : { sealed.get(), main.get() })
				if (map)
					for (const auto& [geometry, record] : *map)
						a_visit(geometry);
		}
	};

	/** @brief At plugin load, after Simulation::Publication::Install: the object family's hooks. */
	void InstallObjects();
	/** @brief With the scene events (SceneWriterFramework elected): the object family's SWF call events. */
	void SubscribeObjectWriters();

	/** @brief The step's object table. Null without a step. */
	const ObjectTable* ReadObjects(const Simulation::Publication::Step* a_step);

	/** @brief The sampling job: a listed geometry's row came from an object record. */
	void NoteObjectRead();
	/**
	* @brief a_property's newest published controlled inputs, sealed or not (latest wins, as ParticleSnapshots). False when it has
	* none. Any thread.
	*/
	bool NewestProperty(const RE::BSShaderProperty* a_property, ControlledShading& a_out);
	/**
	* @brief a_material's texcoord offset (xy) and scale (zw) in TexcoordOffset buffer a_buffer, as a reader that captured
	* a_buffer with a_flips (Simulation::TextureFlips) sees it: from the newest record a float controller published at or before
	* that flip. False when no controller wrote the material in the last few flips: read it live (its buffers hold the same values). Any
	* thread.
	*/
	bool TexcoordsAt(const RE::BSShaderMaterial* a_material, std::uint32_t a_buffer, std::uint64_t a_flips, std::array<float, 4>& a_out);
	/** @brief Whether a_material's newest texcoord record holds different values in its two buffers: 1 or 0, -1 without a record. Any thread. */
	int TexcoordBuffersDiffer(const RE::BSShaderMaterial* a_material);
	/** @brief The shading sample: a slot's controlled inputs came from a property record. */
	void NotePropertyRead();
	/** @brief The sampling job: movers made due by changed records; a_all when the job missed a table and marked every record. */
	void NoteObjectMarks(std::uint64_t a_changed, bool a_all);
}
