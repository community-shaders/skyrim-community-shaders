#pragma once

#include "RenderGraph/BufferRef.h"

#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <rhi.h>

namespace org
{
	class VersionedBuffer;
	class RenderPassBuilder;
	class LatchBlock;
	struct RunRef;
}

namespace RenderGraph
{
	struct DeclaredRefs;
}

namespace SceneRenderer
{
	class DrawnChanges;
	struct FrameGlobals;
	struct BindlessPlacement;

	/** @brief The scene set's buffers written in place. The late twins hold the late poses' rows. */
	enum class FrameValueBuffer : std::uint32_t
	{
		Placements,
		Palettes,
		Shading,
		// Null when no late pose is registered.
		PlacementsLate,
		PalettesLate,
		Count
	};
	inline constexpr std::size_t kFrameValueBuffers = static_cast<std::size_t>(FrameValueBuffer::Count);
	/** @brief In FrameValueBuffer order, then one per registered row set. */
	using FrameValueBuffers = std::vector<std::shared_ptr<org::VersionedBuffer>>;

	/** @brief A buffer's version in the adopted set. */
	struct FrameValueTarget
	{
		RenderGraph::BufferRef ref;  // for the scatter
		std::uint32_t srvIndex = 0;  // for the shaders
		std::uint64_t units = 0;     // rows
		std::uint64_t serial = 0;    // unique per process
		std::uint64_t address = 0;
		std::uint64_t bytes = 0;
	};
	/** @brief In FrameValueBuffers order. */
	using FrameValueTargets = std::vector<FrameValueTarget>;
	struct BindlessShading;
	namespace LatePoses
	{
		struct FramePlan;
	}
	namespace Direct
	{
		struct ViewBatchSet;
		struct SnapshotSpheres;
		struct ForwardRows;
	}

	/**
	 * @brief Makes the values a frame's draws read: placements, skin palettes, shading rows and the registered row sets.
	 *
	 * Two kinds of job share one chain on DCLF's pool. The game half kicks a sampling job per ticket, which samples what moved. The render
	 * half kicks an upload job per render, which applies the tickets up to its own, blends moving rows to the presentation time and stages
	 * what each version lacks for the scatter (FrameValuesScatter.cpp). It then always signals the frame wait timeline, even after a
	 * failure. Only the scatter's batches wait for it, on the GPU.
	 */
	class FrameValues
	{
	public:
		/** @brief A bone takes three. */
		struct PaletteRow
		{
			float v[4];
		};

		static FrameValues& Get();
		/** @brief Start-up. Snapshot/Holders.h. */
		static bool RegisterHolders();

		/** @brief The first-person members' samples, from TakeRootViews to KickSample. */
		struct RootViews;

		/** @brief Reads the engine. Without a listed root the bound is unbounded. Under billboards the row is unturned, and the turn is returned. */
		static PlacementRows::Turn SampleRow(const RE::BSGeometry& a_geometry, const RE::NiAVObject* a_listedRoot, const RE::BSShaderProperty* a_fadeProperty,
			BindlessPlacement& a_out);

		/** @brief Main thread, between the frame's fade updates and its draws: copies the fade nodes that shading derives read, so the job reads none. */
		static void CaptureDeriveNodes(std::vector<ShadingItem>& a_shading);
		/**
		 * @brief Game half, once per ticket. Kicks the game-side row sets and the ticket's sampling job. Without a graph the inputs wait for the
		 * next one. Returns the newest sampling job's sequence, for Kick.
		 */
		std::uint64_t KickSample(std::vector<std::shared_ptr<const PlacementPlan>> a_plans, std::vector<ShadingItem> a_shading,
			std::vector<ShadingFieldValue> a_fieldValues, std::shared_ptr<const FrameGlobals> a_globals, std::shared_ptr<RootViews> a_rootViews);
		/** @brief Game half. The job that takes the values of a capture made now. */
		std::uint64_t NextSample() const;
		/** @brief Any thread. A sampling job whose shading values, or later ones, every later upload sends whole. */
		std::uint64_t SettledSample() const;
		/**
		 * @brief Game half, when the world ends. Lets go of everything that holds the world's objects, since the main menu kicks no job whose
		 * plan would replace them. The kept set is cleared in a turn of the chain.
		 */
		void LeaveWorld();
		/**
		 * @brief Render thread, at the scene's start. Takes the adopted versions and kicks the upload job. a_ticketSample is KickSample's result
		 * for the render's ticket. Returns false without a graph or frame wait timeline, and the frame then waits for nothing.
		 */
		bool Kick(std::shared_ptr<const FrameGlobals> a_globals, std::uint64_t a_ticketSample);
		/** @brief Render thread, before Kick. The upload also writes the late twins. */
		void SetLatePoses(std::shared_ptr<const LatePoses::FramePlan> a_plan);
		/** @brief Render thread, at the depth commit. Draws from here read the late twins. */
		void UseLatePoses();
		/** @brief Game half, before Main::Draw moves the skeleton into its root's space (AE 107123). Samples the members a_claims holds. */
		std::shared_ptr<RootViews> TakeRootViews(const std::vector<std::shared_ptr<const PlacementPlan>>& a_plans, const SetSnapshot* a_claims);
		/** @brief Render thread, before Kick. The CPU pipeline's view batches, kept until replaced. The next upload fills a_forwardRows. */
		void SetViewBatches(std::shared_ptr<const Direct::ViewBatchSet> a_set, std::shared_ptr<Direct::ForwardRows> a_forwardRows = nullptr)
		{
			viewBatches = std::move(a_set);
			forwardRows = std::move(a_forwardRows);
		}
		enum class SphereReader
		{
			ViewLists,
			Streaming,  // without what moves
			Count
		};
		/** @brief Any thread. Asks the next producer for every slot's bound, which is costly. Latest wins. a_answered runs on the producer's thread
		*  once they are posted, so it may only wake a lane; a reader always passes the same one. */
		void RequestSpheres(SphereReader a_reader, void (*a_answered)() = nullptr);
		/** @brief Null if none is newer than the last taken. */
		std::unique_ptr<Direct::SnapshotSpheres> TakeSpheres(SphereReader a_reader);
		/** @brief Any thread, in a declaration. Batches that declare it wait for the frame wait (LateReady::FrameWait). */
		std::shared_ptr<org::VersionedBuffer> FrameWaitBuffer();
		/** @brief Render thread, after the frame's last submission. */
		void EndFrame();
		enum ReadSets : std::uint32_t
		{
			kReadPlacements = 1u << 0,
			kReadPalettes = 1u << 1,
			kReadShading = 1u << 2,
			kReadRowSets = 1u << 3,
			kReadAll = kReadPlacements | kReadPalettes | kReadShading | kReadRowSets,
		};
		/** @brief Any thread, in a declaration. Only declaring batches wait for the upload, so every pass that reads a row set must declare it. */
		void DeclareReads(org::RenderPassBuilder& a_builder, std::uint32_t a_sets = kReadAll);
		/**
		 * @brief Any thread, in the declaration of a graphics pass that runs after the depth commit, outside the scene's epochs, and reads
		 * placements and palettes by PlacementsIndex and PalettesIndex. It only waits for the upload: its recording cannot follow the buffers'
		 * versions, and the scene's earlier passes left them readable by vertex stages.
		 */
		void DeclareReadsBySlot(org::RenderPassBuilder& a_builder);
		/** @brief Any thread, in a declaration. For a row set written through RowSetRef, checked again in Prepare. */
		void DeclareRowSetWrite(org::RenderPassBuilder& a_builder, Api::FrameRowSetId a_pool, std::uint32_t a_sets, RenderGraph::DeclaredRefs& a_out);
		// Render thread: the current frame's descriptors, 0 before the first.
		std::uint32_t PlacementsIndex() const { return frameIndex; }
		std::uint32_t PalettesIndex() const { return paletteIndex; }
		std::uint32_t ShadingIndex() const { return shadingIndex; }
		std::uint32_t RowSetIndex(Api::FrameRowSetId a_pool) const;
		std::uint64_t RowSetAddress(Api::FrameRowSetId a_pool) const;
		/** @brief Writers must declare it with DeclareRowSetWrite. */
		RenderGraph::BufferRef RowSetRef(Api::FrameRowSetId a_pool) const;
		std::uint64_t RowSetRows(Api::FrameRowSetId a_pool) const;
		/** @brief Render thread, once the scene's set is made. */
		void SetBuffers(FrameValueBuffers a_buffers);
		/** @brief Any thread. Empty before the scene's set is made. */
		FrameValueBuffers Buffers() const;
		/** @brief Any thread. False for a GPU-written row set. */
		static bool Scattered(std::size_t a_buffer);
		/** @brief One word per run: the header's view, 0 for nothing to copy. */
		std::shared_ptr<const org::LatchBlock> ScatterLatch();
		/** @brief Render thread, before the commit of an epoch with a scatter submits. Only the first after a Kick scatters. Others zero their old latch. */
		void LatchScatter(const org::RunRef& a_run);
		/** @brief Render thread. */
		bool ScatterTaken() const;
		/** @brief Render thread. The epoch that took the scatter was not submitted, so the next one takes it. */
		void ReturnScatter();
		/** @brief Render thread. Whether there is a graph host with a frame wait timeline. */
		bool Available() const;

		/** @brief Render thread. The rows the render's upload job left, or null while it runs. Valid until EndFrame. Nothing waits for the job. */
		const org::async::KeptChunks<BindlessPlacement>* RowsIfDone() const;
		/** @brief The same, to keep. */
		org::async::KeptElements<BindlessPlacement> SharedRowsIfDone() const;
		const org::async::KeptChunks<PaletteRow>* PalettesIfDone() const;
		const org::async::KeptChunks<BindlessShading>* ShadingIfDone() const;
		/** @brief Render thread, after Kick. Calls a_then once the rows are final: now, or on the upload job's thread before it sends them, so keep it short. */
		void AfterValues(std::function<void(const DrawnChanges&)> a_then);
		static constexpr std::size_t kBuiltInPools = 3;  // placements, palettes, shading

	private:
		FrameValues();
		~FrameValues();
		void DeclareReadsExcept(org::RenderPassBuilder& a_builder, std::uint32_t a_sets, std::size_t a_skip);
		struct Impl;
		std::unique_ptr<Impl> impl;
		std::uint32_t frameIndex = 0, paletteIndex = 0, shadingIndex = 0;
		std::shared_ptr<const Direct::ViewBatchSet> viewBatches;
		std::shared_ptr<Direct::ForwardRows> forwardRows;
	};
}
