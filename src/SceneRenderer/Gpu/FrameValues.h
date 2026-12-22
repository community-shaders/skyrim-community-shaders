#pragma once

#include "RenderGraph/BufferRef.h"

#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"
#include "SceneRenderer/Gpu/ValuesChain.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <optional>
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

	/** @brief The scene set's buffers the frame values write in place. The late twins hold the late poses' rows. */
	enum class FrameValueBuffer : std::uint32_t
	{
		Placements,
		Palettes,
		Shading,
		PlacementsLate,
		PalettesLate,
		Count
	};
	inline constexpr std::size_t kFrameValueBuffers = static_cast<std::size_t>(FrameValueBuffer::Count);
	/** @brief The built-in buffers (FrameValueBuffer order), then a buffer per registered row set (by registration). */
	using FrameValueBuffers = std::vector<std::shared_ptr<org::VersionedBuffer>>;

	/** @brief One frame value buffer's version in the adopted set: what Kick reads and the upload job writes. */
	struct FrameValueTarget
	{
		RenderGraph::BufferRef ref;  // the scatter writes through it
		std::uint32_t srvIndex = 0;  // the shaders read through it
		std::uint64_t units = 0;     // rows the version holds
		std::uint64_t serial = 0;    // the version's, unique per process
		std::uint64_t address = 0;   // its device address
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
	 * @brief Makes the per-frame values a frame's draws read: placements, skin palettes and shading rows.
	 *
	 * Two kinds of job run on DCLF's pool, one after another in kick order (one chain). The game half kicks a sampling job per ticket:
	 * it applies the new placement plans to the set it keeps, samples only what moved under engine-read leases, stages what it changed,
	 * and runs the game-side row sets' samples. The render half kicks an upload job per render: it applies the staged tickets up to its own
	 * to the rows it sends (never a later ticket's, which the game half may sample meanwhile), natively blends the moving rows and palettes
	 * to the render's presentation time (a render draws its ticket's row set, with values blended to presentation time), fills the render's CPU slot (forward
	 * sort rows, live spheres), runs the per-render row sets, and stages the changed rows for the scatter. It then signals the frame-wait
	 * timeline from the CPU, always, even after a failure. Only the scatter's batches wait for that signal on the GPU, and the render
	 * thread never does. Nothing the render half kicks takes an engine-read lease.
	 *
	 * The built-in row sets and the registered row sets are buffers of the scene's set (FrameValueBuffers), one version each, written
	 * in place. The upload job stages the rows each version lacks, and the scatter pass (FrameValuesScatter.cpp) copies them in at
	 * the start of the frame's first DCLF epoch. The graph orders that write after the earlier frames' reads. Rows past a version
	 * wait for a bigger one. A GPU-written row set's pass writes its version itself.
	 */
	class FrameValues
	{
	public:
		/** @brief One float4 of a palette. A bone takes three. */
		struct PaletteRow
		{
			float v[4];
		};

		static FrameValues& Get();
		/** @brief Start-up: the frame values' rows in the holder table (Snapshot/Holders.h). */
		static bool RegisterHolders();

		/** @brief The first-person members' rows and palettes, sampled by the game half. KickSample hands them to its job. */
		struct RootViews;

		/**
		* @brief An object's placement row read from the engine now. Without a listed root the bound is unbounded. Returns the turn of a
		* geometry under billboards, whose world and bound are the unturned ones then, else null.
		*/
		static PlacementRows::Turn SampleRow(const RE::BSGeometry& a_geometry, const RE::NiAVObject* a_listedRoot, const RE::BSShaderProperty* a_fadeProperty,
			BindlessPlacement& a_out);
		/** @brief Diagnostics, render thread. A slot's row read from the engine now. False for a free slot and under a billboard. */
		static bool SampleSlot(const SceneTables& a_tables, std::uint32_t a_slot, BindlessPlacement& a_out);

		/**
		 * @brief Main thread, at the frame values' inputs, after the frame's tree and fade updates and before its draws: the write point of
		 * the fade nodes the shading derives read. Copies the fade node of each Lighting item whose flags have a contribution into it,
		 * so the sampling job reads no node.
		 */
		static void CaptureDeriveNodes(std::vector<ShadingItem>& a_shading);
		/**
		 * @brief Game half, once per ticket (rendered or not). Runs the row sets' frame starts and the game-side row sets' kicks, and kicks the
		 * ticket's sampling job with its one-shot inputs. Without a graph or frame wait timeline the inputs wait for the next one.
		 * Returns the newest sampling job's sequence, which the ticket's renders pass to Kick.
		 */
		std::uint64_t KickSample(std::vector<std::shared_ptr<const PlacementPlan>> a_plans, std::vector<ShadingItem> a_shading,
			std::vector<ShadingFieldValue> a_fieldValues, std::shared_ptr<const FrameGlobals> a_globals, std::shared_ptr<RootViews> a_rootViews);
		/** @brief Game half. The sequence of the sampling job that takes the values of a capture made now. */
		std::uint64_t NextSample() const;
		/** @brief Any thread. A sampling job whose shading values, or later ones, every upload from now on sends whole. */
		std::uint64_t SettledSample() const;
		/**
		 * @brief Game half, when the world ends. Lets go of what holds the world's objects: the kept movers and roots, the written
		 * items, the plans whose jobs are done and the first-person members. In the main menu no ticket kicks a sampling job, so no
		 * plan would come to replace them, and their references would keep the world's geometry and textures. The kept set is the
		 * chain's, so a turn of its own clears it after the jobs kicked before.
		 */
		void LeaveWorld();
		/**
		 * @brief Render thread, at the scene's start, each render. Takes the adopted versions, kicks its upload job after every sampling
		 * job kicked before it, and sets the host's frame wait to its sequence number. The upload sends the rows of the tickets sampled up
		 * to a_ticketSample (the render's ticket's KickSample result), never a later ticket's. Returns false when there is no graph or
		 * frame wait timeline. The frame then waits for nothing.
		 */
		bool Kick(std::shared_ptr<const FrameGlobals> a_globals, std::uint64_t a_ticketSample);
		/** @brief Render thread, before Kick. The frame's upload also writes the late twins (FrameValueBuffer::PlacementsLate, PalettesLate). */
		void SetLatePoses(std::shared_ptr<const LatePoses::FramePlan> a_plan);
		/** @brief Render thread, at the depth commit. Draws from here read the late twins. The shadow epoch keeps the base buffers. */
		void UseLatePoses();
		/**
		 * @brief Game half of the frame start, before Main::Draw moves the skeleton into its root's space (FUN_1414cb020). Applies
		 * a_plans to the first-person members and samples those a_claims holds (none when null). The producer never samples them.
		 */
		std::shared_ptr<RootViews> TakeRootViews(const std::vector<std::shared_ptr<const PlacementPlan>>& a_plans, const SetSnapshot* a_claims);
		/**
		 * @brief Render thread, before Kick. The CPU pipeline's view batches, kept until replaced. Producers fill their live sphere column.
		 * The next producer also fills a_forwardRows, the frame slot's forward sort rows, from the Forward and Refraction lists.
		 */
		void SetViewBatches(std::shared_ptr<const Direct::ViewBatchSet> a_set, std::shared_ptr<Direct::ForwardRows> a_forwardRows = nullptr)
		{
			viewBatches = std::move(a_set);
			forwardRows = std::move(a_forwardRows);
		}
		/** @brief Any thread. Asks the next producer for every slot's bound. Costly, so made only when asked. Latest wins. */
		void RequestSnapshotSpheres();
		/** @brief The newest bounds posted since the last take, or null. */
		std::unique_ptr<Direct::SnapshotSpheres> TakeSnapshotSpheres();
		/** @brief Any thread. Like RequestSnapshotSpheres, in its own slot for texture streaming. */
		void RequestStreamingSpheres();
		/** @brief The newest streaming bounds since the last take, or null. */
		std::unique_ptr<Direct::SnapshotSpheres> TakeStreamingSpheres();
		/** @brief Any thread. Like RequestStreamingSpheres, in its own slot for the ray scene. Only the sphere column is filled. */
		void RequestRaySceneSpheres();
		/** @brief The newest ray scene bounds since the last take, or null. */
		std::unique_ptr<Direct::SnapshotSpheres> TakeRaySceneSpheres();
		/**
		 * @brief First-person particle writes since the last call. The farthest distance from the first-person eye flags a snapshot taken
		 * while the skeleton was in its root's space.
		 */
		struct FirstPersonPaletteStats
		{
			std::uint64_t writes = 0, units = 0;
			float farthest = 0.0f;
		};
		static FirstPersonPaletteStats TakeFirstPersonPaletteStats();
		/**
		 * @brief Any thread, in the scatter's declaration. A late-bound buffer whose declaring batches wait for the frame wait
		 * (LateReady::FrameWait with GraphHost::Desc::scopedFrameWait). The scatter declares it, and DeclareReadsBySlot.
		 */
		std::shared_ptr<org::VersionedBuffer> FrameWaitBuffer();
		/** @brief Render thread, after the frame's last submission. Lets the render's row views and field owners go. */
		void EndFrame();
		/**
		 * @brief Render thread, after Kick. The timeline point the frame's GPU work must wait for, or 0 without a producer.
		 * Work outside ORG's batches must take it at its trigger, before the next Kick moves it.
		 */
		rhi::TimelinePoint FrameWaitPoint() const;
		/** @brief The row sets a pass reads, as bits. */
		enum ReadSets : std::uint32_t
		{
			kReadPlacements = 1u << 0,
			kReadPalettes = 1u << 1,
			kReadShading = 1u << 2,
			kReadRowSets = 1u << 3,
			kReadAll = kReadPlacements | kReadPalettes | kReadShading | kReadRowSets,
		};
		/**
		 * @brief Any thread, in a pass's declaration. Declares the frame's value buffers the pass reads.
		 * With a scoped frame wait only declaring batches wait, so every pass that reads a row set must declare it.
		 */
		void DeclareReads(org::RenderPassBuilder& a_builder, std::uint32_t a_sets = kReadAll);
		/**
		 * @brief Any thread, in the declaration of a graphics-queue pass outside the scene's own epochs, which run after the depth commit.
		 * The pass reads placements and palettes through PlacementsIndex and PalettesIndex, taken each frame. It does not declare the
		 * buffers: they take a new version whenever the scene grows, and a frame segment's recordings change versions only with a frame
		 * revision. Its batch waits for the upload job's signal, and the scene's passes, earlier on the same queue, left the buffers
		 * readable by every vertex stage after the scatter.
		 */
		void DeclareReadsBySlot(org::RenderPassBuilder& a_builder);
		/** @brief Any thread, in a pass's declaration. Declares a registered row set written through RowSetRef, checked again in Prepare. */
		void DeclareRowSetWrite(org::RenderPassBuilder& a_builder, Api::FrameRowSetId a_pool, std::uint32_t a_sets, RenderGraph::DeclaredRefs& a_out);
		/** @brief Render thread. The placement buffer's descriptor for the current frame, 0 before the first. */
		std::uint32_t PlacementsIndex() const { return frameIndex; }
		/** @brief Render thread. The palette buffer's descriptor for the current frame, 0 before the first. */
		std::uint32_t PalettesIndex() const { return paletteIndex; }
		/** @brief Render thread. The shading buffer's descriptor for the current frame, 0 before the first. */
		std::uint32_t ShadingIndex() const { return shadingIndex; }
		/** @brief Render thread. A registered row set's version's descriptor this frame, 0 when there is none. */
		std::uint32_t RowSetIndex(Api::FrameRowSetId a_pool) const;
		/** @brief Render thread. The device address of that version, 0 when there is none. */
		std::uint64_t RowSetAddress(Api::FrameRowSetId a_pool) const;
		/** @brief Render thread. The buffer view ref shaders use for that version. Writers must declare it with DeclareRowSetWrite. */
		RenderGraph::BufferRef RowSetRef(Api::FrameRowSetId a_pool) const;
		/** @brief Render thread. The rows that version holds. */
		std::uint64_t RowSetRows(Api::FrameRowSetId a_pool) const;
		/** @brief Render thread, once the scene's set is made. The buffers built-in and registered row sets are written into. */
		void SetBuffers(FrameValueBuffers a_buffers);
		/** @brief Any thread, in a pass's declaration. Those buffers, empty before the scene's set is made. */
		FrameValueBuffers Buffers() const;
		/** @brief Any thread. Whether the scatter writes buffer a_buffer of Buffers (every one but a GPU-written row set's). */
		static bool Scattered(std::size_t a_buffer);
		/** @brief The scatter pass's latch: one word per run, the header's view (0: nothing to copy). Made on first use. */
		std::shared_ptr<const org::LatchBlock> ScatterLatch();
		/**
		 * @brief Render thread, in a commit of an epoch with a scatter pass, before it submits. The first such commit after a Kick
		 * opens the scatter in its run. Later commits zero theirs, since a published copy's latch keeps what an earlier frame wrote.
		 */
		void LatchScatter(const org::RunRef& a_run);
		/** @brief Render thread. Whether an epoch of this kick took the scatter (LatchScatter). */
		bool ScatterTaken() const;
		/**
		 * @brief Render thread. Gives the scatter back after the epoch that took it was not submitted, so the frame's next epoch
		 * takes it, and the next kick does not count on versions that scatter never wrote.
		 */
		void ReturnScatter();
		/** @brief Render thread. Whether Kick can make values now, which needs a graph host with a frame wait timeline. */
		bool Available() const;

		/**
		 * @brief Render thread. The rows the render's upload job left, or null while it runs: a copy-on-write view the job took, so a
		 * later sampling job never writes what the render reads (it copies the kept array first while a view holds it). Valid until
		 * the next Kick; EndFrame lets it go. Nothing waits for the job: a caller without rows does its work in a later frame.
		 */
		const org::async::KeptChunks<BindlessPlacement>* RowsIfDone() const;
		/** @brief Those rows to keep: they don't change any more. */
		org::async::KeptElements<BindlessPlacement> SharedRowsIfDone() const;
		/** @brief Render thread. The palette rows, likewise. */
		const org::async::KeptChunks<PaletteRow>* PalettesIfDone() const;
		/** @brief Render thread. The shading rows, likewise. */
		const org::async::KeptChunks<BindlessShading>* ShadingIfDone() const;
		/**
		 * @brief Render thread, after Kick. Runs a_then once the render's rows are final, with which of them changed: at once, or on the
		 * upload job's thread before it sends them, so a_then has to be short. The calls come in the order of the uploads. Nothing waits.
		 */
		void AfterValues(std::function<void(const DrawnChanges&)> a_then);
		/**
		 * @brief Diagnostics, render thread, once RowsIfDone gave rows. A slot the render's upload drew blended (presentation interpolation):
		 * its newest sample's world (3x4, row-major), which is what the engine holds; null for a slot drawn as sampled. The first call asks
		 * the uploads to keep these, so the first render after it may answer null.
		 */
		const float* NewestWorld(std::uint32_t a_slot) const;
		/** @brief The producer's counters since the last take. */
		struct Counters
		{
			std::uint64_t frames = 0, sampled = 0, settled = 0, seeded = 0, rowsChanged = 0, skins = 0, paletteRowsChanged = 0, shadingSampled = 0, shadingChanged = 0,
						  wetnessChanged = 0, runs = 0, bytes = 0, sampleUs = 0, uploadUs = 0, maxTotalUs = 0,
						  failures = 0;
			std::uint64_t movers = 0, moversDue = 0, roots = 0, rootsDue = 0, moveKeys = 0, moveNodes = 0;
			// Movers and roots whose settling re-sample was skipped between two main-only passes of one lane step (only the player moves).
			std::uint64_t npcSettlesSkipped = 0;
			// Sampling jobs whose copy group had started before the index lane had made their table.
			ValuesChain::Waits tableWaits;
			// Skin palettes taken from the actor's record while its publish saw the skin replaced and the plan held the older one.
			std::uint64_t unplannedSkins = 0;
			// Palette blocks that kept their rows, or drew nothing, because the skin's bone count changed before the plan did.
			std::uint64_t waitingSkins = 0;
			std::uint64_t plans = 0, planResets = 0, planItems = 0;
			// Native: rows and palette blocks a repeated render drew still. Uploads that sent a later ticket's rows than their own (0 unless
			// renders stopped while tickets piled up), and uploads that held a later ticket's staged rows back. Still entries dropped
			// because their palette block was retired or placed again in another shape.
			std::uint64_t stillRows = 0, stillBlocks = 0, staleBlocks = 0, aheadUploads = 0, heldBack = 0;
			// Field values that waited for a row set's row past the frame's version, and rows past their buffer's version, summed over uploads.
			std::uint64_t fieldsHeld = 0, rowsPastVersion = 0;
			// Native, the presentation blend: rows and palette blocks drawn blended (summed over uploads), entries made, discontinuities
			// that drew a newest sample unblended, and the blend step's time.
			std::uint64_t blendRows = 0, blendBlocks = 0, blendMade = 0, blendBreaks = 0, blendUs = 0;
			// The rows under billboards (summed over uploads), those turned anew, and the turn step's time.
			std::uint64_t turnRows = 0, turnComputed = 0, turnUs = 0, turnMaxUs = 0;
			// Native, the class blocks each render expands with its drawn camera (summed over uploads): blocks expanded and their rows,
			// blocks kept because their copy and the camera were unchanged, blocks expanded by renders that applied no new ticket, and
			// the step's time.
			std::uint64_t heldExpanded = 0, heldRows = 0, heldSkipped = 0, heldRepeats = 0, heldUs = 0;
			// The scatter's staging: the own regions' bytes Kick reserved (summed over uploads), the job's time writing it, uploads whose
			// runs outgrew the table and went whole, uploads written to the overflow region, uploads whose own region held the bound
			// because the overflow was busy, and the overflow region's size.
			std::uint64_t stagingReserved = 0, stagingWriteUs = 0, wholeResends = 0, overflowUploads = 0, fullReservations = 0, overflowBytes = 0;
		};
		/** @brief Takes and resets the counters. */
		Counters TakeCounters();
		/** @brief One buffer's gathered runs and bytes since the last take. */
		struct BufferStats
		{
			const char* name = "";
			std::uint64_t runs = 0, bytes = 0;
		};
		static constexpr std::size_t kBuiltInPools = 3;  // placements, palettes, shading
		/** @brief Any thread. Takes the built-in and registered row sets' counts, and resets them. */
		std::vector<BufferStats> TakeBufferStats();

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
