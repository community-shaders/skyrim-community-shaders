#pragma once

#include "SceneRenderer/Gpu/ObjectRecords.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "Simulation/Publication.h"

#include <ankerl/unordered_dense.h>

namespace RE
{
	class Actor;
	class BSGeometry;
	class BSShaderMaterial;
	class BSShaderProperty;
	class NiAVObject;
	class TESObjectREFR;
}

namespace SceneRenderer::WriterPublish
{
	/** @brief What a mover's row is sampled from. FrameValues' kept movers hold the pointers. */
	struct Target
	{
		const RE::BSGeometry* geometry = nullptr;
		bool rows = true;        // false for a surface only (a skin slot FrameValues does not list)
		RE::FormID actorID = 0;  // the geometry's actor, 0 for none
		// The skin the plan captured, to compare with the one the publish reads.
		const void* skinPartition = nullptr;
		std::uint32_t boneRows = 0;
		std::uint64_t serial = 0;  // one for each stay in the index
	};

	/** @brief FrameValues' sampler of a row's transform half. Reads the engine. Returns the turn under billboards. */
	using TransformFn = PlacementRows::Turn (*)(const RE::BSGeometry&, BindlessPlacement& a_row, bool& a_drawnIsWorld);
	void SetTransformSampler(TransformFn a_sample);

	/** @brief The frame values chain. A writer's key (a reference or node) names the movers it publishes. Returns the index generation. */
	std::uint64_t Index(std::span<const void* const> a_keys, const Target& a_target);
	/** @brief Before a source lets its references go. The geometry's records go at the next seal once no source keys it. */
	void Unindex(std::span<const void* const> a_keys, const RE::BSGeometry* a_geometry, bool a_rows = true);
	/** @brief The frame values chain. */
	void Clear();
	/** @brief Any thread. Moves at every Clear, which drops the older keys. */
	std::uint64_t IndexGeneration();

	// Any thread, after the write.
	/** @brief SceneWriterFramework's moved event (SWF_MOVE_*, SWF_MOVED_KEY_*). */
	void OnMoved(const void* a_key, std::uint32_t a_swfWriter, std::uint32_t a_keyKind);
	/** @brief A DCLF feature's writer moved what a_key names. */
	void OnReservedMove(const void* a_key);
	/** @brief Havok wrote a_node's transform from its rigid body. */
	void OnHavokNode(const RE::NiAVObject* a_node);
	/** @brief A world update by a caller the object family does not list. Publishes what is keyed under a_object's reference. */
	void OnSubtreeUpdated(const RE::NiAVObject* a_object);
	/** @brief A plugin reported that it stored world transforms in a_object or below it, bones included. On its thread, after the stores. */
	void OnWritten(const RE::NiAVObject& a_object);

	// ---- The actor family ----
	//
	// An NPC publishes at the end of its world pass job (SE 40367 / AE 41381, which also runs a ridden mount's), the player at the end of its
	// 3D update (SE 39446 / AE 40522). An actor whose root another caller updated, or whose geometry FrameValues starts drawing, is
	// republished on the main thread at the sync point. Palettes are computed from the bones as UpdateSkinInstance does (AE 77461).
	// Geometries are keys that readers never follow.

	enum class ActorSource : std::uint8_t
	{
		ActorJob,  // the world pass job
		Player3D,
		Republish,  // at the sync point
		Foreign     // another writer's update of the actor's 3D root, on its thread
	};

	/** @brief For Advanced Skin's wetness and Grass Collision's distances. */
	struct ActorVitals
	{
		RE::NiPoint3 position{};
		float stamina = 0.0f;
		float staminaPermanent = 0.0f;
		float staminaTemporary = 0.0f;
		float waterHeight = 0.0f;  // read only in water
		bool dead = false;
		bool inWater = false;
	};

	/** @brief Each bone's origin in its skin's space. The presentation blend turns a bone's rows about it rather than about the skin's origin. */
	using BonePivots = std::vector<std::array<float, 3>>;
	/** @brief a_reuse if it holds the same values, else new ones. */
	std::shared_ptr<const BonePivots> PivotsOf(const RE::NiSkinData& a_data, const std::shared_ptr<const BonePivots>& a_reuse);

	struct ActorGeometry
	{
		const RE::BSGeometry* geometry = nullptr;  // a key
		float transform[28]{};
		PlacementRows::Turn turn;     // under billboards. transform then holds the unturned values
		bool drawnIsWorld = false;    // LOD: the draw's previous world is the current one
		std::uint32_t paletteAt = 0;  // in ActorRecord::palette
		std::uint32_t paletteRows = 0;
		const void* skinPartition = nullptr;  // when sampled, a key
		std::uint32_t skinUnplanned = 0;      // publishes in a row that read another skin than the plan's
		std::shared_ptr<const BonePivots> pivots;
		bool bonesStale = false;              // no palette: the skin is from the actor's earlier 3D, or has an unbound bone
		std::shared_ptr<const void> surface;  // the surface sampler's value, or null
		bool rows = true;                     // false for a surface only
		const void* tintMaterial = nullptr;   // hair or skin tint, a key, or null
		std::array<float, 3> tint{};
	};

	/** @brief Immutable once published. */
	struct ActorRecord
	{
		const void* actor = nullptr;  // a key
		std::uint32_t formID = 0;
		std::uint64_t seq = 0;  // across all actors
		ActorSource source = ActorSource::ActorJob;
		// Main for the player and its mount, whatever thread published.
		Simulation::Publication::Clock clock = Simulation::Publication::Clock::Lane;
		// The lane step the pose is of. A main-thread republish reads an earlier step's pose.
		std::uint64_t laneStep = 0;
		std::vector<ActorGeometry> geometries;  // by geometry address
		std::vector<std::array<float, 4>> palette;
		ActorVitals vitals;
		// Grass Collision's body centres and radii, empty when the sampler is off.
		std::vector<std::array<float, 4>> bodies;

		const ActorGeometry* Find(const RE::BSGeometry* a_geometry) const;
	};

	/** @brief No map is null once published. */
	struct ActorTable
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Actors;
		using Actors = ankerl::unordered_dense::map<const void*, std::shared_ptr<const ActorRecord>>;
		using Geometries = ankerl::unordered_dense::map<const RE::BSGeometry*, const void*>;
		std::shared_ptr<const Actors> actors;          // as of the last seal
		std::shared_ptr<const Actors> main;            // the main thread's records since then
		std::shared_ptr<const Geometries> geometries;  // to the actor

		const ActorRecord* Record(const void* a_actor) const;
		const ActorGeometry* Find(const RE::BSGeometry* a_geometry, const ActorRecord** a_record = nullptr) const;
		/** @brief Calls a_visit(actor, newest record) once for every actor. */
		template <class F>
		void ForEach(F&& a_visit) const
		{
			for (const auto& [actor, record] : *actors)
				if (!main->contains(actor))
					a_visit(actor, *record);
			for (const auto& [actor, record] : *main)
				a_visit(actor, *Record(actor));
		}
	};

	/** @brief At plugin load, after Simulation::Publication::Install. */
	void InstallActors();

	/** @brief Grass Collision's sampler of body centres and radii, called on the actor's writer thread. a_out is empty before. */
	using BodiesFn = void (*)(RE::Actor& a_actor, std::vector<std::array<float, 4>>& a_out);
	void SetBodiesSampler(BodiesFn a_sample);

	/** @brief Advanced Skin's sampler, called where the record is made. Returns a_previous when nothing it reads changed. */
	using SurfaceFn = std::shared_ptr<const void> (*)(RE::BSGeometry& a_geometry, const std::shared_ptr<const void>& a_previous);
	void SetSurfaceSampler(SurfaceFn a_sample);

	const ActorTable* ReadActors(const Simulation::Publication::Step* a_step);

	/** @brief In a write hook, with a_geometry in the world. The palette from the bones as they are now. False, with a_out empty, when one is missing. */
	bool SamplePaletteRows(const RE::BSGeometry& a_geometry, std::vector<std::array<float, 4>>& a_out);

	/** @brief Main thread, at the capture. a_visit runs once, under the index lock, with the actor's geometries whose bones are readable. */
	void VisitReadableSkins(const RE::TESObjectREFR& a_actor, const std::function<void(std::span<const RE::BSGeometry* const>)>& a_visit);

	// ---- The object family ----
	//
	// A geometry that no actor owns publishes when a writer moved it, on the writer's thread after the write:
	// - graph animation (SE 19726 / AE 20120) and the cells' world pass, at their moved events in Cell animations' job threads;
	// - reference moves (Update3DPosition, SE 19115 / AE 19517) and projectiles (SE 42946 / AE 44126, main thread);
	// - DCLF features' own writers (Extensions::PushReservedMove);
	// - Animated cell object update (SE 38143 / AE 39100), at the job's end, when the writes have reached the children;
	// - the world updates that job queues (SE 36019 / AE 36995), which write the subtree after the cells' world pass;
	// - any other NiAVObject::Update of a reference's 3D, a switch's catch-up of its new child, and a plugin's own UpdateDownwardPass.

	/** @brief At plugin load, after Simulation::Publication::Install. */
	void InstallObjects();
	/** @brief When SceneWriterFramework is elected. */
	void SubscribeObjectWriters();

	const ObjectTable* ReadObjects(const Simulation::Publication::Step* a_step);
}
