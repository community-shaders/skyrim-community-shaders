#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace RE
{
	class NiRefObject;
	class NiNode;
	class BSGeometry;
}

namespace DCLF::Features::Faces
{
	/**
	 * @brief Dynamic shapes' positions: an NPC's face shapes, and those under any other node, such as RaceMenu's overlays. No draw or upload
	 * reads a shape's dynamic data itself.
	 *
	 * A hook around each head's whole morph job (AE 26999) also copies what other plugins' hooks on the morph call wrote. One after the stage
	 * join (AE 39096 +0x4D) compares the shapes no morph job writes with their last snapshot. The scene walk takes the first snapshot, since
	 * the morph stage does not run while a load's hold pauses the game, and never queues some heads.
	 *
	 * A record holds the dynamic shapes directly under one node (its head). It is triple-buffered, so neither side waits and all shapes of a
	 * head come from one morph run. A writer finds it in the newest published map, which keeps it for as long as the writer reads.
	 */
	class FaceSnapshots
	{
	public:
		static FaceSnapshots& Get();

		static bool RegisterHolders();

		/** @brief Main thread only. */
		void Install();
		/** @brief Both hooks or neither: each takes shapes the other does not. */
		static void Preflight();

		/** @brief After another plugin reported that it rewrote a_shape's positions outside the head's morph job. Any thread. */
		void Retake(const RE::BSGeometry& a_shape);

		/** @brief float4 per vertex. */
		struct ShapeView
		{
			// Without positions: whether a capture will still publish them. False when the shape has no head, isn't dynamic or has no data yet.
			bool waiting = false;
			const float* positions = nullptr;
			std::uint32_t vertexCount = 0;
			std::uint64_t generation = 0;  // unique across all heads
			// The writer never reuses a backing that a view still owns.
			std::shared_ptr<const std::vector<float>> owner;
		};
		// The scene walk functions below run on one thread at a time.

		/** @brief Frees the records nobody reads any more (TakeReleased). */
		void BeginWalk();
		/** @brief a_shape is drawn as one of a_head's shapes from now on, or of none's when null. */
		void List(RE::BSGeometry* a_shape, const RE::NiNode* a_head);
		/** @brief With a head's last shape its record goes, at the next walk. */
		void Unlist(const RE::BSGeometry* a_shape);
		/**
		 * @brief Visits the listed shapes of each head with a new snapshot, and of each whose shapes changed since. Those have no view and must be
		 * written again, which rebuilds the record.
		 */
		void TakeChanges(const std::function<void(RE::BSGeometry* a_shape, ShapeView* a_view)>& a_visit);
		struct ShapeInput
		{
			RE::BSGeometry* shape = nullptr;  // of a dynamic type (DynamicGeometryType), referenced by the caller
			std::uint32_t vertexCount = 0;    // 0: the shape's data tells
		};
		/**
		 * @brief Makes or rebuilds the record of a_shape's head, under which it is listed. Empty, and the head is not drawn, while it has no
		 * snapshot. a_shapes is called only on the head's first shape this walk.
		 */
		ShapeView Shape(const RE::BSGeometry* a_shape, RE::NiNode* a_head, const std::function<void(std::vector<ShapeInput>&)>& a_shapes);
		/** @brief Freed records' engine references, to release where a last release is safe, never on the scene work. */
		void TakeReleased(std::vector<RE::NiRefObject*>& a_out);
		~FaceSnapshots();

	private:
		FaceSnapshots();
		struct Impl;
		std::unique_ptr<Impl> impl;
		struct MorphHook;
		struct StageJoinHook;
	};
}
