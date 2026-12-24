#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace RE
{
	class NiRefObject;
	class BSDynamicTriShape;
	class NiNode;
	class BSGeometry;
}

namespace DCLF::Features::Faces
{
	/**
	 * @brief Dynamic shapes' positions: an NPC's face shapes, copied out by hooks in the engine's own face morph job, and the dynamic
	 * shapes under any other node, such as RaceMenu's face overlays.
	 *
	 * This way no draw or upload reads BSDynamicTriShape::dynamicData. One hook runs after each head's whole morph job
	 * (0x1404334e0), so it also copies what other plugins' hooks on the morph call wrote. Another runs after the stage join
	 * (0x1406d36fd), for the shapes no morph job writes. The first snapshot is the scene walk's, when it adds the shapes: the morph
	 * stage does not run while a load's hold pauses the game, and never queues some heads.
	 * See docs/development/skyrim-engine-notes.md, "Face morphing".
	 *
	 * A record holds the dynamic shapes directly under one node (its head). No morph job runs for a node that is not a face node, and
	 * nothing says when its shapes' positions are written: they can share a head's data, which the morph job writes. So the stage join
	 * compares them with their last snapshot and takes a new one when they differ.
	 *
	 * Each head is triple-buffered, so neither side waits and all shapes of a head come from the same morph run.
	 * A retired record is freed only after a later morph stage completes, because no job outlives a stage join.
	 */
	class FaceSnapshots
	{
	public:
		static FaceSnapshots& Get();

		static bool Enabled();

		/** @brief Start-up: the face records' rows in the holder table (Snapshot/Holders.h). */
		static bool RegisterHolders();

		/** @brief Main thread only. */
		void Install();
		/** @brief Both hooks or neither. The stage join hook is what frees retired snapshots' engine references. */
		static void Preflight();

		/**
		 * @brief Takes a head's positions again after another plugin rewrote those of a_shape and reported it. Needed for
		 * a write made outside the head's morph job: the job's own hook copies what is written inside it. Any thread.
		 */
		void Retake(const RE::BSGeometry& a_shape);

		/** @brief float4 per vertex. */
		struct ShapeView
		{
			// Without positions: whether a capture will publish them (a morph job holds the head, or the shape's data is not set yet and
			// the walk captures it once it is), or none can (no head, no dynamic shape).
			bool waiting = false;
			const float* positions = nullptr;
			std::uint32_t vertexCount = 0;
			std::uint64_t generation = 0;  // unique across all heads
			// Pins the whole head update. The writer never reuses a backing that a view still owns.
			std::shared_ptr<const std::vector<float>> owner;
		};
		struct HeadView
		{
			struct ShapeRange
			{
				std::uint32_t ordinal = 0;
				std::uint32_t offsetFloats = 0;
				std::uint32_t vertexCount = 0;
			};
			// Fresh on every registration or rebuild. The head pointer is only a lookup key, not a lasting identity.
			std::uint64_t recordId = 0;
			std::uint64_t generation = 0;
			std::vector<ShapeRange> shapes;
			std::shared_ptr<const std::vector<float>> owner;
		};

		// The scene walk functions below run on one thread at a time.

		/** @brief Lists heads with a fresh snapshot and heads whose shapes changed, so callers need not visit every head each frame. */
		void BeginWalk(std::vector<const RE::NiNode*>& a_published, std::vector<const RE::NiNode*>& a_stale);
		struct ShapeInput
		{
			RE::BSDynamicTriShape* shape = nullptr;  // the caller holds a reference
			std::uint32_t vertexCount = 0;           // 0: the shape's data tells (DataVertices)
		};
		/**
		 * @brief Registers the head or rebuilds its record, and returns the shape's positions. Empty while the head has no snapshot.
		 * The head is not drawn then. a_shapes is called only on the head's first shape this walk.
		 */
		ShapeView Shape(const RE::BSGeometry* a_shape, RE::NiNode* a_head, const std::function<void(std::vector<ShapeInput>&)>& a_shapes);
		/** @brief Hands over freed records' engine references. Release them where a last release is safe, never on the scene work. */
		void TakeReleased(std::vector<RE::NiRefObject*>& a_out);
		/** @brief Like Shape but registers nothing. */
		ShapeView View(const RE::BSGeometry* a_shape, const RE::NiNode* a_head);
		HeadView HeadSnapshot(const RE::NiNode& a_head);
		/** @brief Call when the head's last face shape leaves the scene. */
		void Release(const RE::NiNode* a_head);
		void EndWalk();

		struct Stats
		{
			std::uint32_t heads = 0;           // live records
			std::uint32_t acquired = 0;        // heads with a fresh snapshot this walk
			std::uint32_t withoutSnapshot = 0; // heads the walk saw with none yet
			std::uint32_t walkCaptured = 0;    // first snapshots the walk took itself
			std::uint32_t rebuilt = 0;         // records rebuilt this walk
			std::uint32_t retired = 0, freed = 0;
		};
		Stats TakeStats();

		/** @brief Safe from any thread. */
		struct WriterStats
		{
			std::uint32_t jobCaptures = 0, stageCaptures = 0, mismatches = 0, stages = 0;
			std::uint32_t compared = 0;  // records compared at the join
			double compareUs = 0.0;      // all comparisons and their captures
		};
		WriterStats TakeWriterStats();

		~FaceSnapshots();

	private:
		FaceSnapshots();
		struct Impl;
		std::unique_ptr<Impl> impl;
		struct MorphHook;
		struct StageJoinHook;
	};
}
