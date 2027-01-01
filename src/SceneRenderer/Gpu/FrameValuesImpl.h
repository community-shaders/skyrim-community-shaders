#pragma once

#include "RenderGraph/BufferRefs.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/DrawnChanges.h"
#include "SceneRenderer/Gpu/FrameValueStaging.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/LatePoses/LatePoseOverrides.h"
#include "Utils/Zones.h"
#include <Render/PassBuilders.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Tracy/TracyC.h>

#include "SceneRenderer/EngineAccess/SkinPalettes.h"

#include "SceneRenderer/Gpu/Blend/Reference.h"
#include "SceneRenderer/Gpu/Blend/Tracks.h"
#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Observe/PoseEvents.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/Direct.h"
#include "SceneRenderer/Render/Direct/Recorder.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/EngineAccess/Capture/MeshReleaseWatch.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "SceneRenderer/Gpu/FrameValuesScatter.h"
#include "SceneRenderer/Gpu/SceneTable.h"
#include "SceneRenderer/Gpu/SceneValues.h"
#include "SceneRenderer/Gpu/ValuesChain.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Step.h"
#include "Snapshot/Retire.h"
#include "Utils/Clocks.h"
#include "Utils/Switches.h"
#include <ORGModuleServices/Async/LatestSlot.h>
#include <ORGModuleServices/Async/OnceGate.h>
#include <ORGModuleServices/ElasticCapacity.h>
#include <ORGModuleServices/GrowthPolicy.h>
#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/LatchBlock.h>
#include <Render/Runtime/IUploadService.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>
#include <rhi_interop.h>

#include <ankerl/unordered_dense.h>

namespace SceneRenderer
{
	namespace
	{
		using Plan = PlacementPlan;
		using PaletteRow = FrameValues::PaletteRow;

		/** @brief Whether a_node is above a_object. a_node is never dereferenced. */
		inline bool Under(const RE::NiAVObject& a_object, const void* a_node)
		{
			bool under = false;
			if (ScenePublish::OnChainOf(&a_object, a_node, under) == ScenePublish::ChainState::Unknown)
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::OnChain, &a_object, [&] { return Engine::LiveReads::Describe(&a_object, "hidden body test"); });
			return under;
		}

		// Let go on the main thread.
		template <class T>
		void ReleaseLater(RE::NiPointer<T>& a_reference)
		{
			if (a_reference)
				Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(a_reference)));
		}

		// A producer never drops an engine reference: the engine lane does.
		inline void ReleaseItem(Plan::Item& a_item)
		{
			ReleaseLater(a_item.geometry);
			ReleaseLater(a_item.listedRoot);
		}

		struct ShadingFieldRange
		{
			std::size_t offset = 0, bytes = 0;
		};
		constexpr std::array<ShadingFieldRange, Extensions::kShadingRowFields> kShadingFieldRanges{ {
			{ offsetof(BindlessShading, skinPerGeometry), sizeof(BindlessShading::skinPerGeometry) },
			{ offsetof(BindlessShading, landscapeSeams), sizeof(BindlessShading::landscapeSeams) },
			{ offsetof(BindlessShading, skinMaterial), sizeof(BindlessShading::skinMaterial) },
		} };

		static_assert(sizeof(BindlessShading::skinPerGeometry) <= sizeof(ShadingFieldValue::value));
	}

	/**
	 * Three owners share this state:
	 * - Game half: what the next sampling job is given.
	 * - Chain: the sampling and upload jobs, one at a time in the order ValuesChain gives them, so they need no lock.
	 * - Render thread: the frame's kicked buffers, its scatter and what the last submission still holds.
	 * A sampling job's results wait in a ticket (Staged) for an upload whose render names that sample or a later one.
	 */
	struct FrameValues::Impl
	{
		enum Part : std::size_t
		{
			kPlacements,
			kPalettes,
			kShading
		};

		Impl();

		struct Registered
		{
			const Api::FrameRowSet* entry = nullptr;
			std::optional<std::uint64_t> sampleFloor;  // chain: of a game-side sample's build
		};

		// Render thread.
		struct LateStage
		{
			std::shared_ptr<const LatePoses::FramePlan> plan;
			bool active = false;  // the kicked job writes the late twins
		} late;
		// Set once the set is made. Read by pass declarations on any thread.
		std::atomic<std::shared_ptr<const FrameValueBuffers>> setBuffers;
		std::shared_ptr<org::LatchBlock> scatterLatch;
		std::once_flag scatterLatchMade;
		// Render thread. The first scatter commit after Kick takes the staging.
		FrameValueTargets targets;
		std::uint32_t IndexOf(FrameValueBuffer a_buffer) const { return targets[static_cast<std::size_t>(a_buffer)].srvIndex; }
		/** @brief Where an upload is staged: its frame slot's slice of the adopted version. */
		struct StagingSlice
		{
			std::shared_ptr<const FrameValueStaging> memory;
			std::uint32_t slice = 0;
			explicit operator bool() const { return memory != nullptr; }
		};
		StagingSlice staging;
		// The frame that last took each slice.
		std::array<std::uint64_t, FrameValueStaging::kSlices> sliceFrames{};
		bool scatterTaken = false;
		// Chain. What each version holds: confirmed once its scatter ran, else pending. A frame no epoch scattered is sent again.
		struct Filled
		{
			std::uint64_t serial = 0, epoch = 0;
			bool valid = false;
		};
		// By FrameValueBuffers index, then the registered row sets.
		std::vector<Filled> confirmed, pending;
		bool lastUploadLate = false;
		// Chain. The shading field owners that the version's rows name.
		std::shared_ptr<const std::vector<std::shared_ptr<const void>>> confirmedOwners, pendingOwners;
		struct ScatterPiece
		{
			std::uint32_t buffer = 0;
			const void* data = nullptr;
			std::uint64_t bytes = 0, dstOffset = 0;
		};
		std::vector<ScatterPiece> scatterPieces;
		// Values sent instead of the rows there, by buffer. A piece covers each of them.
		std::array<std::vector<org::StreamingUploadRange>, kFrameValueBuffers> scatterPatches;
		std::vector<org::StreamingUploadRange> gatherRanges;
		using ResourceOwners = std::vector<std::shared_ptr<const void>>;
		std::shared_ptr<ResourceOwners> frameFieldOwners;
		std::deque<std::pair<std::uint64_t, std::shared_ptr<ResourceOwners>>> retiredFieldOwners;

		void RetireFieldOwners()
		{
			if (frameFieldOwners)
				retiredFieldOwners.emplace_back(::RenderGraph::Frame::Retirement::SubmittedPoint(), std::move(frameFieldOwners));
			const auto completed = ::RenderGraph::Frame::Retirement::Clock()->Completed();
			while (!retiredFieldOwners.empty() && retiredFieldOwners.front().first <= completed)
				retiredFieldOwners.pop_front();
		}

		// Producer-owned, for the CPU rows.
		std::unordered_map<std::uint64_t, std::shared_ptr<const void>> fieldOwners;
		std::vector<ShadingFieldValue> pendingFieldValues;
		std::unique_ptr<Registered[]> registered;
		std::size_t registeredCount = 0;
		// Render thread: each pool's descriptor this frame.
		std::vector<std::uint32_t> registeredIndex;
		// Per pool, for writer passes (RowSetRef). Made before any declaration.
		std::vector<std::shared_ptr<RenderGraph::RefLatch>> poolRefLatches;
		std::shared_ptr<const Plan> plan;
		ankerl::unordered_dense::map<const void*, Plan::Item> rootViewMovers;
		std::vector<std::shared_ptr<const Plan>> unsampled;
		std::vector<ShadingItem> unsampledShading;
		std::vector<ShadingFieldValue> unsampledFieldValues;
		// Game half: the plans each sampling job applies, held until it is done.
		std::deque<std::pair<std::uint64_t, std::shared_ptr<const Plan>>> plans;
		// Render thread. The upload job's sequence is the GPU's frame wait value.
		std::uint64_t seq = 0;
		bool kicked = false;
		// Game half.
		std::uint64_t sampleSeq = 0;
		ValuesChain chain;
		// The most object slots a sampling kick's shading rows held, for the perRender row sets.
		std::atomic<std::uint64_t> shadingSlots{ 0 };
		// Chain: the last upload's floors, for tickets applied outside an upload. Floors only rise, so an older one is safe.
		std::array<std::optional<std::uint64_t>, kBuiltInPools> drawnFloors;

		// Sampling jobs only. What each job changes is staged, so a render never sends a later ticket's rows than its own.
		KeptWholeArray<BindlessPlacement> rows;
		std::vector<PaletteRow> palettes;  // by block offset, one half each: a drawn block's previous half is what was drawn
		KeptWholeArray<BindlessShading> shading;
		// The render thread may read these once done reaches seq, until EndFrame. The next upload job replaces them only after the next Kick.
		org::async::KeptElements<BindlessPlacement> renderRows;
		org::async::KeptElements<PaletteRow> renderPalettes;
		org::async::KeptElements<BindlessShading> renderShading;
		bool UploadDone() const { return seq && done.load(std::memory_order_acquire) >= seq; }
		// Tells a registered row set's producer whether its Kick is still the newest.
		std::atomic<std::uint64_t> kickedSeq{ 0 };
		std::vector<std::uint8_t> listed;
		std::vector<std::uint8_t> blockListed;
		std::vector<std::uint8_t> shadingListed;
		// Written items under an actor that are no movers (a guard's shield), keyed under the actor so its records hold them. A null actor
		// means the owner walk found none.
		struct WrittenItem
		{
			Plan::Item item;
			const void* actor = nullptr;
			RE::FormID actorID = 0;
			std::uint64_t listedAt = 0;
		};
		ankerl::unordered_dense::map<const void*, WrittenItem> writtenItems;
		std::uint64_t writtenJobs = 0;
		static constexpr std::uint64_t kWrittenKeepJobs = 120;  // an item leaves after this many jobs without a listing
		void ClearWrittenItems();
		/** @brief At the world's end, since only a new world's plan would release the owners. */
		void ClearWrittenSlots();
		// Written items that are no movers, by slot. A move key makes one due again, so a static moved in place (setpos, MoveTo, a Havok
		// settle) is sampled where it went.
		struct WrittenSlot
		{
			Plan::Item item;
			std::vector<const void*> keys;
			bool due = false;
		};
		ankerl::unordered_dense::map<std::uint32_t, WrittenSlot> writtenSlots;
		ankerl::unordered_dense::map<const void*, std::vector<std::uint32_t>> writtenKeys;
		std::vector<std::uint32_t> dueWritten;  // listed by the next sampling job
		void IndexWritten(const Plan::Item& a_item);
		void UnindexWritten(std::uint32_t a_slot, std::uint64_t a_released);
		std::vector<std::uint32_t> listedSlots, listedBlocks;
		enum RowPrevious : std::uint8_t
		{
			kKeepPrevious,     // only the sun entry or fade node was written
			kDrawnPrevious,    // a continued object
			kSampledPrevious,  // a new object, or LOD
		};
		// The clock a row's values step on, for the presentation blend. Without one the row draws its newest value. First-person rows blend in
		// the first-person camera's space, and the player's third-person rows take the render's body turn.
		enum RowClock : std::uint8_t
		{
			kNoClock = 0,
			kMainClock = 1,
			kLaneClock = 2,
			kClockMask = 3,
			kFirstPersonRow = 4,
			kPlayerBody = 8,
			// With kFirstPersonRow: never blended (PaletteRowsWrite::blends false).
			kNewestOnly = 16,
		};
		static std::uint8_t RowClockOf(Simulation::Publication::Clock a_clock)
		{
			return a_clock == Simulation::Publication::Clock::Main ? kMainClock : kLaneClock;
		}
		static std::uint8_t ActorClockOf(const WriterPublish::ActorRecord& a_record)
		{
			constexpr RE::FormID kPlayer = 0x14;
			return RowClockOf(a_record.clock) | (a_record.formID == kPlayer ? kPlayerBody : 0);
		}
		/** @brief The turn of a row under billboards, and the palette block it turns too. */
		struct RowTurn
		{
			PlacementRows::Turn turn;
			std::uint32_t block = kNoObjectSlot;

			RowTurn() = default;
			/** @brief For the owner of the block of a_rows rows at a_offset. */
			RowTurn(PlacementRows::Turn a_turn, std::uint32_t a_offset, std::uint32_t a_rows) :
				turn(std::move(a_turn)), block(turn && a_rows && PlacementRows::TurnPaletteRows(*turn) == a_rows ? a_offset : kNoObjectSlot) {}
			bool operator==(const RowTurn& a_other) const { return block == a_other.block && PlacementRows::SameTurn(turn, a_other.turn); }
		};
		/** @brief What a slot's ticket says beside its sampled row. */
		struct SlotSample
		{
			// Of this job's write. Staging clears both.
			RowPrevious previous = kKeepPrevious;
			std::uint8_t clock = kNoClock;
			RowTurn turn;  // kept. A row with a turn holds the unturned values.
		};
		std::vector<SlotSample> slotSamples;
		static constexpr std::uint32_t kNotStaged = ~0u;
		enum BlockKind : std::uint8_t
		{
			kNewBlock,        // at rest: both halves are its sample
			kContinuedBlock,  // its previous half is what was drawn
			kClassBlock,      // a class's rows, with no previous half
		};
		struct StagedBlock
		{
			std::uint32_t offset = 0, rows = 0;
			BlockKind kind = kNewBlock;
			std::uint8_t clock = kNoClock;
			std::shared_ptr<const WriterPublish::BonePivots> pivots;  // what the blend turns its bones about
			// Set by StageBlocks: its first row in the ticket's palettes, and a continued block's first group in columns.
			std::uint32_t at = 0, columns = kNotStaged;
		};
		/** @brief A class block that every render expands from a copy (PaletteRowsWrite::held). A null copy returns to the sampled rows. */
		struct HeldBlock
		{
			std::uint32_t offset = 0, rows = 0;
			std::uint8_t paletteClass = 0;  // index - 1
			bool firstPerson = false;
			std::shared_ptr<const void> copy;
		};
		/**
		 * @brief A first-person anchor: world = rotation x local + eye, at the first-person eye (CameraSample::firstPersonEye for a sample,
		 * FrameCamera::FirstPersonEye for a render). A member's place relative to it is its animation alone. The world camera won't do:
		 * the eye trails it by one update's step, which varies.
		 */
		using BlendCamera = Blend::Camera;
		static BlendCamera BlendCameraOf(const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_eye)
		{
			BlendCamera camera;
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j)
					camera.r[i * 3 + j] = a_rotation.entry[i][j];
			camera.e[0] = a_eye.x;
			camera.e[1] = a_eye.y;
			camera.e[2] = a_eye.z;
			return camera;
		}
		static Api::PaletteRowsCamera PaletteCameraOf(const BlendCamera& a_camera)
		{
			Api::PaletteRowsCamera camera{ .valid = true };
			std::copy_n(a_camera.r, 9, camera.rotation);
			std::copy_n(a_camera.e, 3, camera.eye);
			return camera;
		}
		/** @brief A sampling job's source seconds per clock (0 unknown) and its first-person anchor. */
		struct SampleTimes
		{
			std::array<double, Snapshot::PresentationClock::kClocks> clock{};
			BlendCamera camera;
			bool haveCamera = false;

			/** @brief The time on a row's clock, 0 without one. */
			double Of(std::uint8_t a_clock) const { return a_clock & kClockMask ? clock[(a_clock & kClockMask) - 1u] : 0.0; }
			/**
			 * @brief a_clock, or kNoClock if this sample can't blend on it: its row then draws the newest value. A first-person member needs only the
			 * anchor, with Motion Interpolation off too (one sample, no blend).
			 */
			std::uint8_t Usable(std::uint8_t a_clock) const
			{
				const bool usable = Snapshot::PresentationClock::Available() && (a_clock & kFirstPersonRow ? haveCamera : Of(a_clock) > 0.0);
				return usable ? a_clock : static_cast<std::uint8_t>(kNoClock);
			}
		};
		/**
		 * @brief Whom a slot's row or a palette block belongs to. A new owner starts anew: no blend, its previous value its current one, and a
		 * block draws nothing before its first good sample. An item of a released generation or an older one is stale.
		 */
		struct Owner
		{
			const void* geometry = nullptr;  // null for none
			std::uint64_t generation = 0;
			std::uint64_t released = 0;  // the newest generation released here
			bool continues = false;      // its last sample was good, and it has been kept since
		};
		std::vector<Owner> rowOwners, blockOwners;  // chain owned
		static bool Stale(const std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation)
		{
			return a_generation && a_at < a_owners.size() && a_generation <= a_owners[a_at].released;
		}
		/** @brief Whether the rows are the item's own, and whether they continue its last good sample. */
		struct Claim
		{
			bool own = false, continued = false;
		};
		static Claim ClaimOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, const void* a_geometry, std::uint64_t a_generation);
		static void ReleaseOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation);
		/** @brief a_item left the kept set: its rows start anew at its next sample. */
		void Leave(const Plan::Item& a_item);
		/** @brief Blend entries that end before a ticket's writes: a slot's, or all that overlap a block's rows. */
		struct Retired
		{
			std::uint32_t first = 0, rows = 0;
			bool block = false;
		};
		std::vector<Retired> sampledRetired;
		std::vector<StagedBlock> sampledBlocks;
		std::vector<HeldBlock> sampledHeld;
		std::vector<std::pair<std::uint64_t, std::shared_ptr<const void>>> sampledFieldOwners;  // null erases. These four are the running job's
		/**
		 * @brief What one sampling job changed, until an upload of its ticket or a later one applies it. Update n+1 is sampled while the render
		 * thread may still draw ticket n, whose rows it must not touch. The blend's tracks point at the samples in here, counted by uses.
		 * A ticket no track points at is filled again.
		 */
		struct Staged
		{
			std::uint64_t seq = 0;  // the sampling job's
			SampleTimes times;
			std::size_t rowCount = 0, paletteCount = 0, shadingCount = 0;               // the sampled arrays' sizes
			std::vector<std::pair<std::uint32_t, std::uint32_t>> rowRuns, shadingRuns;  // (first, count)
			Blend::PlainBuffer<BindlessPlacement> rows;
			std::vector<RowPrevious> rowModes;  // by element of rows, like rowClocks
			std::vector<std::uint8_t> rowClocks;
			std::vector<std::pair<std::uint32_t, RowTurn>> turns;  // by slot
			Blend::PlainBuffer<PaletteRow> palettes;               // the blocks' rows
			Blend::PlainBuffer<Blend::MatrixGroup> columns;        // the continued blocks' rows, for the kernels
			Blend::PlainBuffer<BindlessShading> shading;
			std::vector<StagedBlock> blocks;
			std::vector<HeldBlock> held;
			std::vector<Retired> retired;  // applied before the ticket's rows
			std::vector<std::pair<std::uint64_t, std::shared_ptr<const void>>> fieldOwners;
			std::vector<Staged*>* spares = nullptr;  // spareTickets
			std::uint32_t uses = 0;                  // samples the tracks point at
			bool open = false;                       // a job still fills or applies it
			bool folding = false;                    // FoldTickets copies its samples out
			void Clear();
		};
		std::deque<Staged*> staged;
		std::vector<std::unique_ptr<Staged>> tickets;  // all of them
		std::vector<Staged*> spareTickets;
		// Without renders the tracks keep their last samples. Past this many tickets those move to one.
		static constexpr std::size_t kMaxTickets = 32;
		Staged& TakeTicket();
		/** @brief a_ticket is spare once no track points at it. */
		void CloseTicket(Staged& a_ticket);
		void FoldTickets();
		/** @brief Copies sampledBlocks' rows, and the columns of the continued ones. */
		void StageBlocks(Staged& a_ticket);
		// Without renders, tickets past this many go to the drawn rows early.
		static constexpr std::size_t kMaxStaged = 8;
		void StageSampled(std::uint64_t a_seq, const SampleTimes& a_times);
		void ApplyStaged(std::uint64_t a_through);
		void ApplyOne(Staged& a_staged);
		void OpenDrawnBuilds(const std::array<std::optional<std::uint64_t>, kBuiltInPools>& a_floors);
		// Chain. The rows uploads send: the tickets applied in order, up to the render's. Every previous value is what the last upload drew.
		struct Drawn
		{
			KeptWholeArray<BindlessPlacement> rows;
			KeptWholeArray<PaletteRow> palettes;
			KeptWholeArray<BindlessShading> shading;
			std::uint64_t applied = 0;  // the newest sampling job
		} drawn;
		// Chain. The class blocks that renders expand, by offset.
		struct HeldEntry
		{
			std::uint32_t rows = 0;
			std::uint8_t paletteClass = 0;
			bool firstPerson = false;
			std::shared_ptr<const void> copy;
			// First person: the sample's anchor, which the copy's placement row is moved from.
			Api::PaletteRowsCamera anchor;
			// What the drawn rows were expanded from, or null. Held, so no newer copy can take its address.
			std::shared_ptr<const void> expanded;
			Api::PaletteRowsCamera expandedCamera;
			std::uint32_t liveRows = 0;  // the drawn rows past these are zero
		};
		std::map<std::uint32_t, HeldEntry> heldBlocks;
		std::vector<Api::PaletteRowsExpandWrite> heldWrites;
		static constexpr std::size_t kExpandGrain = 32;  // blocks per expand call
		std::vector<std::uint32_t> heldOffsets;
		/** @brief Drops the held blocks that overlap the block. a_keepSame keeps exactly it. */
		void ShrinkPalettes(std::size_t a_count);
		void EraseHeld(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame);

		// Chain. The presentation blend. A continued row or block gets a track of up to three timed samples, and each upload draws the pair around
		// its presentation time. Without a clock, or with Motion Interpolation off, the track holds the newest sample alone. A ticket writes no
		// values of such a row, since the blend replaces them. A track leaves once its newest sample was drawn twice, so that its previous value is
		// the same and a repeated snapshot draws without motion.
		/** @brief A track's sample. */
		struct InTicket
		{
			Staged* ticket = nullptr;
			std::uint32_t at = 0;
			std::uint32_t columns = kNotStaged;

			void Take() { ++ticket->uses; }
			void Drop()
			{
				if (--ticket->uses == 0 && !ticket->open)
					ticket->spares->push_back(ticket);
				ticket = nullptr;
			}
			const float* Row() const { return ticket->rows[at].world; }
			const float* Palette() const { return ticket->palettes[at].v; }
			const Blend::MatrixGroup* Columns() const { return &ticket->columns[columns]; }
		};
		struct RowTrack : Blend::Track<InTicket>
		{
			std::uint32_t first = 0, numbers = 0;
		};
		struct BlockTrack : Blend::Track<InTicket>
		{
			std::uint32_t first = 0, numbers = 0;
			// Without pivots a matrix turns about the skin's origin, so a bone far from it moves off the line between its samples.
			std::shared_ptr<const WriterPublish::BonePivots> pivots;
		};
		/** @brief The first matrix is in world space, the others in the row's. */
		struct InTurn
		{
			PlacementRows::Turn turn;
			void Take() {}
			void Drop() { turn.reset(); }
			const float* Matrices() const { return turn->front().data(); }
		};
		struct TurnTrack : Blend::Track<InTurn>
		{
			std::uint32_t rows = 0;    // TurnBlendedRows
			std::vector<float> drawn;  // by the last upload
		};
		Blend::TrackList<RowTrack> rowBlends;
		Blend::TrackList<BlockTrack> blockBlends;                           // by every palette row a block covers
		ankerl::unordered_dense::map<std::uint32_t, TurnTrack> turnBlends;  // by slot
		const BlockTrack* BlockTrackOf(std::uint32_t a_offset, std::uint32_t a_rows) const
		{
			const auto* track = blockBlends.Find(a_offset);
			return track && track->first == a_offset && track->numbers == a_rows && track->count ? track : nullptr;
		}
		std::uint64_t blendEpoch = 0;
		// The newest applied ticket's times, the ones before (a still row's last value holds until then) and its first-person anchor.
		std::array<double, Snapshot::PresentationClock::kClocks> appliedTime{}, appliedBefore{};
		BlendCamera appliedCamera, appliedCameraBefore;
		std::vector<std::uint64_t> blendRedo;
		/** @brief What ApplyOne's steps share. */
		struct Applying
		{
			Staged& ticket;
			Staged* made = nullptr;  // holds what was drawn, as samples made while applying
			const BlendCamera* CameraOf(std::uint8_t a_clock) const { return a_clock & kFirstPersonRow ? &ticket.times.camera : nullptr; }
		};
		Staged& MadeTicket(Applying& a_applying);
		/** @brief The time on a clock of the ticket before the newest applied one. */
		double AppliedBefore(std::uint8_t a_clock) const { return a_clock & kClockMask ? appliedBefore[(a_clock & kClockMask) - 1u] : 0.0; }
		/** @brief The sample time before this ticket's, if the drawn value can hold until it, else 0. */
		double HeldUntil(const Applying& a_applying, std::uint8_t a_clock) const;
		void NoteApplied(const Applying& a_applying);
		void ApplyRetired(const Staged& a_staged);
		void ApplyRows(Applying& a_applying);
		void ApplyTurn(const Applying& a_applying, std::uint32_t a_slot, std::uint8_t a_clock, RowPrevious a_mode, const RowTurn& a_turn);
		/** @brief a_at: the row in the ticket. a_held: the drawn row. */
		void PushRow(Applying& a_applying, std::uint32_t a_slot, std::size_t a_at, RowPrevious a_mode, BindlessPlacement& a_held);
		void ApplyBlocks(Applying& a_applying);
		/** @brief a_current: the drawn rows. */
		void PushBlock(Applying& a_applying, const StagedBlock& a_block, const float* a_current);
		void ApplyHeld(const Staged& a_staged);
		struct Job;
		/** @brief What the blend's steps share. */
		struct Blending
		{
			const Job& job;
			const Blend::Kernels& kernels;
			const BlendCamera& place;
			bool reset = false;      // a cut, a teleport, a load or a pause: draw the newest samples
			bool bodyTurns = false;  // the player's body follows the drawn camera's look input
			Blend::Heading bodyTurn;

			bool Turns(std::uint8_t a_clock) const { return bodyTurns && (a_clock & kPlayerBody); }
			template <class S>
			Blend::Drawn At(Blend::Track<S>& a_track) const;
		};
		struct RowBatch;
		void BlendRows(const Blending& a_blending);
		void FlushRows(RowBatch& a_batch, const Blend::Kernels& a_kernels);
		/** @brief By the scalar reference: first-person members, and the player's body while it turns. */
		static void RowValue(const Blending& a_blending, const RowTrack& a_track, const Blend::Drawn& a_drawn, float (&a_out)[Blend::kRowBlendWidth]);
		void BlendBlocks(const Blending& a_blending);
		/** @brief The matrices the kernel left, by the scalar reference. */
		void RedoMatrices(const Blending& a_blending, const BlockTrack& a_track, const Blend::Drawn& a_drawn, float* a_current) const;
		void BlendTurns(const Blending& a_blending);
		// The drawn rows under billboards, which each upload turns to its render's camera (TurnDrawn).
		struct Turned
		{
			PlacementRows::Turn turn;
			std::uint32_t block = kNoObjectSlot;
			bool changed = true;  // since the last upload's turn
			bool drawn = false;
			float world[12]{}, bound[4]{};
			std::vector<PaletteRow> palette;  // the block's
		};
		ankerl::unordered_dense::map<std::uint32_t, Turned> turnedRows;  // by slot
		Api::PaletteRowsCamera turnCamera;                               // of the last turn
		void EraseTurned(std::uint32_t a_slot)
		{
			turnedRows.erase(a_slot);
			turnBlends.erase(a_slot);
		}
		std::vector<std::array<float, 4>> lastSphere;
		std::vector<std::uint64_t> sphereSeq;
		struct SphereRequest
		{
			std::atomic<bool> wanted{ false };
			std::atomic<void (*)()> answered{ nullptr };  // set before wanted
			org::async::LatestSlot<Direct::SnapshotSpheres> slot;
		};
		std::array<SphereRequest, static_cast<std::size_t>(SphereReader::Count)> sphereRequests;

		// The moved-only sampling: plans are deltas onto the kept movers and roots, found by move key.
		struct KeptMover
		{
			Plan::Item item;
			std::vector<const void*> keys;
			bool live = false, keyed = false, everyFrame = false;
		};
		struct KeptRoot
		{
			RE::NiPointer<RE::NiAVObject> root;
			std::vector<Plan::Item> dependents;
			ankerl::unordered_dense::map<const void*, std::uint32_t> dependentAt;
			std::vector<const void*> keys;
			bool live = false, keyed = false;
		};
		std::vector<KeptMover> keptMovers;
		std::vector<KeptRoot> keptRoots;
		std::vector<std::uint32_t> freeMovers, freeRoots;
		ankerl::unordered_dense::map<const void*, std::uint32_t> moverAt, rootAt;
		std::size_t liveMovers = 0, liveRoots = 0;
		// For the holder table, since only the chain may read the sets: what they held after the last turn.
		std::atomic<std::size_t> chainHeld{ 0 };
		struct Keyed
		{
			std::vector<std::uint32_t> movers, roots;
		};
		ankerl::unordered_dense::map<const void*, Keyed> keyIndex;
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::uint32_t>> slotRoots;
		// Class items with palette rows, due every frame.
		std::vector<std::uint32_t> everyFrameMovers;
		std::vector<std::uint32_t> newMovers, newRoots;  // due once
		void ApplyPlan(const Plan& a_plan);
		void ClearKept();
		void KeyMover(std::uint32_t a_mover);
		void UnkeyMover(std::uint32_t a_mover);
		void KeyRoot(std::uint32_t a_root);
		void UnkeyRoot(std::uint32_t a_root);
		void UpsertMover(const Plan::Item& a_item);
		void RemoveMover(const void* a_geometry);
		void UpsertRoot(const Plan::Root& a_root);
		void RemoveRoot(const void* a_node);
		void RemoveDependent(const void* a_node, const void* a_geometry);
		void ListSlotRoot(const Plan::Item& a_item, std::uint32_t a_root);
		void UnlistSlotRoot(const Plan::Item& a_item, std::uint32_t a_root);
		// What the last job saw, to find the newly sealed records.
		std::uint64_t actorsVersionSeen = 0;
		std::uint64_t objectsVersionSeen = 0;
		std::uint64_t sceneSeen = 0;
		// Since the scene family was handed it.
		bool keptChanged = true;
		void HandKeptSet();
		ankerl::unordered_dense::map<const void*, std::uint64_t> actorSeqSeen;
		std::vector<std::uint8_t> moverDue, rootDue;
		std::vector<std::uint32_t> dueMovers, dueRoots;
		// The third-person root the last job hid (FrameGlobals::thirdPersonHidden). A change resamples its movers.
		const void* hiddenRoot = nullptr;
		std::vector<const void*> watchedList;
		ankerl::unordered_dense::set<const void*> watchedPartitions;
		std::atomic<std::uint64_t> done{ 0 };
		// Made on first use.
		std::shared_ptr<org::VersionedBuffer> frameWaitBuffer;
		std::once_flag frameWaitBufferMade;
		std::atomic<std::uint64_t> sampledSeq{ 0 };
		// The newest sampling job an upload applied. Uploads never go back to an older ticket's rows.
		std::atomic<std::uint64_t> settledSample{ 0 };
		void NoteSampleDone(std::uint64_t a_seq) { sampledSeq.store(a_seq, std::memory_order_release); }

		/** @brief A first-person member, sampled in the game half before Main::Draw moves the skeleton into its root's space. */
		struct RootViewSample
		{
			std::uint32_t slot = kNoObjectSlot, layerSlot = kNoObjectSlot, boneOffset = 0, boneRows = 0;
			std::uint64_t slotGeneration = 0, layerGeneration = 0, blockGeneration = 0;
			const void* geometry = nullptr;
			PlacementRows::Turn turn;
			BindlessPlacement row{}, layer{};
			// Empty when the live sample failed.
			std::vector<PaletteRow> palette;
			std::shared_ptr<const WriterPublish::BonePivots> pivots;
		};

		// Main thread: the last SampleRootViews' pivots by geometry, shared while unchanged.
		ankerl::unordered_dense::map<const void*, std::shared_ptr<const WriterPublish::BonePivots>> rootViewPivots;

		struct Job
		{
			bool upload = false;             // else a sampling job
			std::uint64_t seq = 0;           // the upload's frame wait value, or the sampling job's sequence
			std::uint64_t ticketSample = 0;  // an upload's: the newest ticket it may apply
			const Plan* plan = nullptr;
			std::vector<const Plan*> written;
			std::vector<ShadingItem> shadingItems;
			std::vector<ShadingFieldValue> fieldValues;
			std::shared_ptr<ResourceOwners> fieldResources;
			// Covers the newest slot an item names, even before a plan does: a dropped item is never named again, and its row would stay zero.
			std::size_t shadingSlots = 0;
			std::shared_ptr<const FrameGlobals> globals;
			std::shared_ptr<const Simulation::Publication::Step> sim;
			// Set before a sampling job is dispatched. Null for an upload.
			std::shared_ptr<const ScenePublish::SceneTable> scene;
			SampleTimes times;
			// The rest is an upload's. Its render's values at Kick:
			Snapshot::PresentationClock::Frame present;
			// the first-person anchor,
			BlendCamera place;
			bool havePlace = false;
			// the drawn main camera, for the held class blocks,
			Api::PaletteRowsCamera drawnCamera;
			// the same for the spheres' readers,
			Direct::SphereCamera sphereCamera;
			// and the turn of the player's body (FrameCamera::PlayerBodyTurn).
			Snapshot::FrameCamera::BodyTurn bodyTurn;
			FrameValueTargets targets;
			StagingSlice staging;  // empty when no version is adopted
			bool lastScattered = false;
			// The CullFrame the render thread told its sites this job publishes.
			Direct::CullPromise cullPromise;
			struct RegisteredPart
			{
				std::shared_ptr<const void> input;
				std::optional<std::uint64_t> oldestContentEpoch;
			};
			std::vector<RegisteredPart> registered;
			std::shared_ptr<rhi::TimelinePtr> timeline;
			std::vector<RootViewSample> rootViewSamples;
			// By class index - 1.
			std::array<Api::PaletteRowsInput, Api::kPaletteRowsClasses> paletteInputs{};
			std::shared_ptr<const Direct::ViewBatchSet> viewBatches;
			std::shared_ptr<Direct::ForwardRows> forwardRows;  // let go of once filled
			std::shared_ptr<const LatePoses::FramePlan> latePlan;
			std::shared_ptr<org::async::OnceGate> changesReady;  // null while nobody asks for the changes
		};
		// Written by the upload jobs. The render thread may read it from the gate's opening to its next Kick.
		DrawnChanges drawnChanges;
		bool changesWanted = false;                          // render thread
		std::shared_ptr<org::async::OnceGate> changesReady;  // the last kick's
		void FollowChanges(const Job& a_job);
		// The late copies' rows and the ranges they overrode in the last send, which the next build marks changed.
		LatePoses::Rows lateRows;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> lateDirtyPlacements, lateDirtyPalettes;
		std::vector<org::StreamingUploadRange> overrideRanges;
		void BuildLateRows(const Job& a_job);
		/** @brief After a failed upload. */
		void MarkLateDirty();
		struct Listed
		{
			const Plan::Item* item;
			bool palette;
			bool mover = false;      // else a written item
			bool continued = false;  // the slot's row continues its last good sample
			bool paletteContinued = false;
			bool own = false;  // the slot's row holds its own samples
			bool paletteOwn = false;
		};
		void KeyWrittenItems(const std::vector<Listed>& a_items);
		static constexpr std::size_t kSampleGrain = 64;
		// A particle system item also counts its rows.
		static constexpr std::size_t kSampleChunkCost = 64;
		static constexpr std::size_t kSampleRowsPerUnit = 24;
		// Per chunk, since the journals are single-threaded.
		struct Changed
		{
			std::vector<std::uint32_t> slots;
			std::vector<StagedBlock> blocks;
			std::vector<HeldBlock> held;
			// Had no good sample this time.
			std::vector<std::uint32_t> unsampledSlots, unsampledBlocks;
			void Clear()
			{
				slots.clear();
				blocks.clear();
				held.clear();
				unsampledSlots.clear();
				unsampledBlocks.clear();
			}
		};
		// Kept across frames so nothing allocates per frame.
		std::vector<Listed> sampleItems;
		std::vector<Changed> sampleChanged;
		std::vector<std::size_t> sampleBounds;
		std::vector<const ShadingItem*> shadingItemsScratch;
		struct SampleOut
		{
			std::vector<BindlessPlacement>& out;
			std::vector<PaletteRow>& paletteOut;
			std::vector<SlotSample>& samples;
			const void* hiddenRoot = nullptr;  // the rows under it are hidden
			const WriterPublish::ActorTable* actors = nullptr;
			const WriterPublish::ObjectTable* objects = nullptr;
			const ScenePublish::SceneTable& scene;
			// The skin partitions RaceMenu is copying. An item holding one checks its skin for a swap.
			const ankerl::unordered_dense::set<const void*>* watched = nullptr;
		};
		/** @brief Writes a slot's row if it or its turn changed. A new owner's is written even when equal, so the drawn rows start anew. */
		static bool WriteRow(const SampleOut& a_out, std::uint32_t a_slot, const BindlessPlacement& a_row, bool a_own, SlotSample a_sample)
		{
			auto& row = a_out.out[a_slot];
			auto& sample = a_out.samples[a_slot];
			if (a_own && std::memcmp(&row, &a_row, sizeof(row)) == 0 && sample.turn == a_sample.turn)
				return false;
			row = a_row;
			sample = std::move(a_sample);
			return true;
		}
		/**
		 * @brief Writes a skin's palette block if it changed and lists it in a_blocks. A new owner's block is listed even when its rows match,
		 * since the drawn rows can hold a class block's last expansion.
		 */
		static void WritePalette(const SampleOut& a_out, std::uint32_t a_offset, std::uint32_t a_rows, bool a_own, bool a_continued, std::uint8_t a_clock, const void* a_palette,
			std::vector<StagedBlock>& a_blocks,
			const std::shared_ptr<const WriterPublish::BonePivots>& a_pivots = {});
		struct PaletteRun
		{
			const Api::PaletteRowsContribution* entry = nullptr;
			std::vector<Api::PaletteRowsItem> items;
		};
		using PaletteRuns = std::array<PaletteRun, Api::kPaletteRowsClasses>;
		struct Deferred
		{
			const Listed* listed = nullptr;
			std::size_t slotsAt = 0;
			std::uint32_t paletteClass = 0, write = 0, paletteAt = 0;
			void* state = nullptr;
			bool renderExpands = false;  // its write could hand a copy (PaletteRowsWrite::held)
			bool hidden = false;
			BindlessPlacement row{};
		};
		struct DeferredChunk
		{
			std::array<Deferred, kSampleGrain> items;
			std::array<Api::PaletteRowsWrite, kSampleGrain> writes;
			std::uint32_t count = 0, rowCount = 0;
			std::vector<PaletteRow> rows;
		};
		struct ItemScratch
		{
			BindlessPlacement row, layer;
			DeferredChunk* deferred = nullptr;
			std::array<std::size_t, Api::kPaletteRowsClasses> cursors{};
		};
		void ListItem(const Plan::Item& a_item, bool a_mover, std::size_t a_rows, std::size_t a_blocks, std::vector<Listed>& a_items);
		void MarkSampledRoots();
		BlendCamera sampledAnchor;  // the last job's first-person anchor
		void ApplyRootViewSamples(const Job& a_job, const SampleOut& a_out);
		static void SampleBounds(const std::vector<Listed>& a_items, std::vector<std::size_t>& a_bounds);
		void SampleItems(const Job& a_job, const std::vector<Listed>& a_items, const SampleOut& a_out, std::vector<Changed>& a_changed);
		static void BeginPaletteRuns(const Job& a_job, const std::vector<Listed>& a_items, PaletteRuns& a_runs);
		static void SampleChunk(const Job& a_job, const std::vector<Listed>& a_items, const PaletteRuns& a_runs, std::size_t a_begin, std::size_t a_end,
			const SampleOut& a_out, Changed& a_mine);
		/** @brief What an item's transform half is read from this time. */
		struct RowSource
		{
			const float (*transform)[28] = nullptr;  // null: the slot keeps its last
			PlacementRows::Turn turn;
			std::uint8_t clock = kNoClock;  // for the presentation blend. A placement's row has none and draws its newest value.
			bool drawnIsWorld = false;
			const WriterPublish::ActorGeometry* actor = nullptr;
			const WriterPublish::ActorRecord* record = nullptr;
		};
		/** @brief For a third-person item that no class places. */
		static RowSource SourceOf(const Listed& a_listed, const SampleOut& a_out, Changed& a_mine);
		static void SampleListed(const Listed& a_listed, const PaletteRuns& a_runs, const SampleOut& a_out, Changed& a_mine, ItemScratch& a_scratch);
		static Deferred& Defer(const Listed& a_listed, std::uint32_t a_class, const Api::PaletteRowsItem& a_classItem, ItemScratch& a_scratch);
		static void WriteDeferred(const Job& a_job, const PaletteRuns& a_runs, DeferredChunk& a_deferred);
		static void FinishDeferred(const SampleOut& a_out, Changed& a_mine, DeferredChunk& a_deferred);
		static void SamplePalette(const Plan::Item& a_item, bool a_continued, bool a_own, const SampleOut& a_out, Changed& a_mine,
			const WriterPublish::ActorGeometry* a_published, const WriterPublish::ActorRecord* a_record);
		/** @brief The block had no good sample. A new owner's is zeroed, so it does not draw the last owner's rows. */
		static void UnsampledPalette(const Plan::Item& a_item, bool a_own, const SampleOut& a_out, Changed& a_mine);
		void SampleRoots(const SampleOut& a_out, std::vector<std::vector<std::uint32_t>>& a_rootChanged);
		void MarkSampled(const std::vector<Changed>& a_changed, const std::vector<std::vector<std::uint32_t>>& a_rootChanged);
		// Game half.
		static void FrameStartRegistered(const std::shared_ptr<const FrameGlobals>& a_globals, bool a_perRender);
		void ApplyRootViewPlans(const std::vector<std::shared_ptr<const Plan>>& a_plans);
		void QueuePlans(std::vector<std::shared_ptr<const Plan>>& a_plans);
		void MakeRegistered();
		void KickRegistered(Job& a_job, const FrameGlobals* a_globals, bool a_perRender);
		void SampleRootViews(const std::vector<std::shared_ptr<const Plan>>& a_plans, const SetSnapshot& a_claims, std::vector<RootViewSample>& a_out);
		void RunSample(Job& a_job);
		void RunUpload(Job& a_job);
		void SampleRenderSide(const Job& a_job, bool a_startsCulls);
		/** @brief Draws each blend entry at the render's presentation time. */
		void BlendDrawn(const Job& a_job);
		/** @brief Turns the rows under billboards, and their palettes, to the render's camera. After BlendDrawn. */
		void TurnDrawn(const Job& a_job);
		/** @brief Expands the held class blocks whose copy or camera changed. After BlendDrawn. */
		void ExpandHeld(const Job& a_job);
		/** @brief Dispatched once its scene table is made and the chain reaches it. */
		struct PendingSample
		{
			Job job;
		};
		void RunPendingSample(PendingSample& a_pending);
		void Sample(const Job& a_job);
		void ApplyPlans(const Job& a_job);
		void TrackSphere(std::uint64_t a_seq, std::uint32_t a_slot, const BindlessPlacement& a_row);
		void PostSnapshotSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out);
		static void StoreLiveSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out);
		/** @brief For Observe/PoseEvents.h. Each palette is read on demand. */
		void NotifyPalettesDrawn(const Job& a_job);
		bool ReadDrawnPalette(const Job& a_job, std::uint32_t a_offset, std::uint32_t a_rows, ::DCLF::Diagnostics::DrawnPalette& a_out, std::vector<float>& a_scratch);
		void StoreForwardRows(Job& a_job, const std::vector<BindlessPlacement>& a_out);
		void MarkMover(std::uint32_t a_mover);
		void MarkRoot(std::uint32_t a_root);
		void MarkDue(const Job& a_job);
		void SampleShadingRows(const Job& a_job, std::size_t a_slots);
		enum class Pools
		{
			GameSide,
			RenderSide,
			All
		};
		template <class Call>
		void ForEachRegistered(const Job& a_job, Pools a_pools, Call&& a_call);
		void Upload(const Job& a_job);
		/** @brief Every buffer's pieces for the scatter, in send order. */
		void GatherAll(const Job& a_job);
		/** @brief Gather for a registered row set, through its emit. */
		void GatherPool(const Job& a_job, std::size_t a_pool, std::uint64_t a_contentEpoch, const void* a_view, Api::FrameRowSetProducer::EmitRowsFn a_emit);
		/** @brief The oldest content the version holds, or nullopt when it is written whole next. */
		std::optional<std::uint64_t> HeldEpoch(const Job& a_job, std::size_t a_buffer) const;
		/** @brief The rows a_buffer's version lacks, as scatter pieces. a_overrides are sorted, disjoint ranges of a_rows sent instead of the rows there. */
		template <class T>
		void Gather(const Job& a_job, FrameValueBuffer a_buffer, const KeptWholeArray<T>& a_rows, std::span<const org::StreamingUploadRange> a_overrides = {});
		/** @brief Queues gatherRanges as a buffer's scatter pieces. */
		void QueueGathered(const Job& a_job, std::size_t a_buffer, std::uint64_t a_contentEpoch);
		std::uint64_t gathered = 0;  // chain: buffers, by bit
		/** @brief Copies the pieces into the staging and makes the sends pending. Throws when they outgrow it, which the bound rules out. */
		void WriteScatter(const Job& a_job);
		/** @brief What each buffer sends, for WriteScatter's error. */
		std::string DescribePieces(const Job& a_job) const;
		/** @brief The oldest content a version holds, by array. nullopt keeps nothing. */
		std::array<std::optional<std::uint64_t>, kBuiltInPools> DrawnFloors(const Job& a_job, bool a_lateCounted) const;
		/** @brief The journal keeps only this build's changes, which staging reads. */
		template <class T>
		static void BeginSampledBuild(KeptWholeArray<T>& a_rows)
		{
			a_rows.BeginBuild(a_rows.ContentEpoch());
		}
		/** @brief The new rows are zeroed and marked. */
		template <class T>
		static void GrowTo(KeptWholeArray<T>& a_rows, std::size_t a_count)
		{
			if (a_rows.Size() >= a_count)
				return;
			const std::size_t first = a_rows.Size();
			a_rows.Mutable().resize(a_count, T{});
			a_rows.MarkRange(first, a_count - first);
		}
	};

	template <class Call>
	void FrameValues::Impl::ForEachRegistered(const Job& a_job, Pools a_pools, Call&& a_call)
	{
		struct Owner
		{
			Impl& impl;
			const Job& job;
		} owner{ *this, a_job };
		const auto send = [](void* a_owner, std::size_t a_pool, std::size_t, std::uint64_t a_contentEpoch, const void* a_view,
							  Api::FrameRowSetProducer::EmitRowsFn a_emit) {
			auto& [impl, job] = *static_cast<Owner*>(a_owner);
			impl.GatherPool(job, a_pool, a_contentEpoch, a_view, a_emit);
		};
		for (std::size_t i = 0; i < a_job.registered.size(); ++i) {
			const auto& entry = *registered[i].entry;
			if (entry.gpuWritten || (a_pools == Pools::GameSide && entry.perRender) || (a_pools == Pools::RenderSide && !entry.perRender))
				continue;
			const auto& part = a_job.registered[i];
			Api::FrameRowSetProducer producer;
			producer.seq = a_job.seq;
			producer.globals = a_job.globals.get();
			producer.scene = a_job.scene.get();
			producer.input = &part.input;
			if (a_job.upload && kFrameValueBuffers + i < a_job.targets.size())
				producer.rows = a_job.targets[kFrameValueBuffers + i].units;
			producer.oldestContentEpoch = part.oldestContentEpoch;
			producer.send = send;
			producer.owner = &owner;
			producer.pool = i;
			a_call(entry, producer);
		}
	}
}
