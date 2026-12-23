// FrameValues' implementation state, shared by the files that define its members (FrameValues*.cpp). Not for other users.

#pragma once

#include "SceneRenderer/Gpu/DrawnChanges.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/OnceGate.h"
#include "SceneRenderer/Gpu/MeshDetail.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "RenderGraph/BufferRefs.h"
#include "Utils/Zones.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/LatePoses/LatePoseOverrides.h"
#include <Render/PassBuilders.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <Tracy/TracyC.h>

#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/EngineAccess/SkinPalettes.h"

#include "RenderGraph/Async/LatestSlot.h"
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
#include "Snapshot/MotionTrace.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "StallProbe.h"

#include <bit>
#include <deque>
#include <cmath>
#include <optional>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <unordered_map>

#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "SceneRenderer/Gpu/FrameValueMoves.h"
#include "SceneRenderer/Gpu/FrameValuesScatter.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Gpu/SceneValues.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "SceneRenderer/Settings/Switches.h"
#include "PoseWatch.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameStaging.h"
#include "Utils/Switches.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Step.h"
#include "Snapshot/CopyGroup.h"
#include <ORGModuleServices/ElasticCapacity.h>
#include <ORGModuleServices/GrowthPolicy.h>
#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/LatchBlock.h>
#include <Render/Runtime/IUploadService.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>
#include <rhi_interop.h>

#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <chrono>

namespace SceneRenderer
{
	namespace
	{
		using Plan = PlacementPlan;
		using PaletteRow = FrameValues::PaletteRow;

		/** @brief Whether a_node is on a_object's parent chain, from the scene tree. A miss is counted and answers no. a_node is never dereferenced. */
		inline bool Under(const RE::NiAVObject& a_object, const void* a_node)
		{
			bool under = false;
			if (ScenePublish::OnChainOf(&a_object, a_node, under) == ScenePublish::ChainState::Unknown)
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::OnChain, &a_object, [&] { return Engine::LiveReads::Describe(&a_object, "hidden body test"); });
			return under;
		}

		// Engine references go to the retire queue, let go on the main thread.
		template <class T>
		void ReleaseLater(RE::NiPointer<T>& a_reference)
		{
			if (a_reference)
				EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(a_reference)));
		}

		/**
		 * @brief Where the uploads' own staging regions live: the arena's memory, device-local where the device has it. The scatter
		 * reads video memory about three times faster than host memory, and the job writes either equally fast.
		 */
		constexpr auto kStagingMemory = org::FrameArena::OversizeMemory::Arena;
		/** @brief The largest scatter staging area kStagingMemory holds. A larger one is in host memory. */
		constexpr std::uint64_t kVideoStagingBytes = 4 * FrameValuesScatter::kStagingPartBytes;

		/** @brief A staging area's regions in order (FrameValues::Impl::AcquireParts), kept alive by the area's holder. */
		using StagingParts = std::vector<const org::FrameArena::Region*>;
	}

	namespace
	{
		struct ShadingFieldRange
		{
			std::size_t offset = 0, bytes = 0;
		};
		constexpr std::array<ShadingFieldRange, Extensions::kShadingRowFields> kShadingFieldRanges{ {
			{ offsetof(BindlessShading, skinPerGeometry), sizeof(BindlessShading::skinPerGeometry) },
			{ offsetof(BindlessShading, landscapeSeams), sizeof(BindlessShading::landscapeSeams) },
			{ offsetof(BindlessShading, skinMaterial), sizeof(BindlessShading::skinMaterial) },
			{ offsetof(BindlessShading, waterMaterial), sizeof(BindlessShading::waterMaterial) },
		} };

		/** @brief a_field's registration, or null. */
		inline const Extensions::ShadingFieldEntry* FieldEntryOf(Api::ShadingRowField a_field)
		{
			for (const auto& entry : Extensions::ShadingFields())
				if (entry.contribution.field == a_field)
					return &entry;
			return nullptr;
		}
		static_assert(sizeof(BindlessShading::skinPerGeometry) <= sizeof(ShadingFieldValue::value));
	}

	struct FrameValues::Impl
	{
		enum Part : std::size_t
		{
			kPlacements,
			kPalettes,
			kShading
		};
		static constexpr std::array<const char*, kBuiltInPools> kPartNames{ "placements", "palettes", "shading" };

		/** @brief One buffer's runs and bytes sent since the last take. */
		struct Sent
		{
			std::atomic<std::uint64_t> runs{ 0 }, bytes{ 0 };
		};

		Impl();

		/** @brief A registered row set, made with the built-in ones (the features' row sets are all registered at install). */
		struct Registered
		{
			const Extensions::FrameRowSetEntry* entry = nullptr;
			Sent sent;
			std::optional<std::uint64_t> sampleFloor;  // chain: the floor a game-side sample opens its build at
		};

		// The built-in row sets' counters, by part.
		std::array<Sent, kBuiltInPools> builtInSent;
		// Render thread.
		struct LateStage
		{
			std::shared_ptr<const LatePoses::FramePlan> plan;
			bool active = false;  // the kicked job writes the late twins, and UseLatePoses switches to them
		} late;
		// The scene set's buffers, set once the set is made. Read by pass declarations on any thread.
		mutable std::mutex setBuffersLock;
		FrameValueBuffers setBuffers;
		std::shared_ptr<org::LatchBlock> scatterLatch;
		std::once_flag scatterLatchMade;
		// Render thread. The kicked job's targets and its scatter header, which the first scatter commit after Kick takes.
		FrameValueTargets targets;
		RenderGraph::Staging scatterHeader;
		bool scatterTaken = false;
		// Chain. What each version holds once the scatter that wrote it ran (confirmed), and what the last upload sent (pending).
		// An upload confirms the last one's pending only when Kick saw its scatter taken, so a frame no epoch scattered is sent again.
		struct Filled
		{
			std::uint64_t serial = 0, epoch = 0;
			bool valid = false;
		};
		// By FrameValueBuffers index: the built-in buffers, then the registered row sets.
		std::vector<Filled> confirmed, pending;
		bool lastUploadLate = false;
		// Chain. The shading field owners the version's rows name, confirmed like the rows.
		std::shared_ptr<const std::vector<std::shared_ptr<const void>>> confirmedOwners, pendingOwners;
		// Chain. The upload's pieces for the scatter, in send order.
		struct ScatterPiece
		{
			std::uint32_t buffer = 0;
			const void* data = nullptr;
			std::uint64_t bytes = 0, dstOffset = 0;
		};
		std::vector<ScatterPiece> scatterPieces;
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

		// Producer-owned: references follow the CPU rows. The version keeps the last confirmed upload's (confirmedOwners).
		std::unordered_map<std::uint64_t, std::shared_ptr<const void>> fieldOwners;
		std::vector<ShadingFieldValue> pendingFieldValues;
		// Chain. Field values that name a pool row (Api::ShadingFieldContribution::rowsOf), by slot * kShadingRowFields + field, until
		// the frame's version of the row set holds the row. Meanwhile the upload sends the field's earlier bytes instead (HoldFields).
		struct HeldField
		{
			std::uint32_t pool = 0, row = 0;
			std::array<float, Api::kShadingFieldValueFloats> previous{};
			bool sent = false;  // an upload sent previous, so the value goes out again once it is released
		};
		std::unordered_map<std::uint64_t, HeldField> heldFields;

		std::unique_ptr<Registered[]> registered;
		std::size_t registeredCount = 0;
		// Render thread: each pool's version's descriptor this frame.
		std::vector<std::uint32_t> registeredIndex;
		// A writer pass's ref latch per pool, set by RowSetRef. Made with the pools, before any declaration.
		std::vector<std::shared_ptr<RenderGraph::RefLatch>> poolRefLatches;
		std::shared_ptr<const Plan> plan;
		std::uint64_t planSerial = 0;
		ankerl::unordered_dense::map<const void*, Plan::Item> rootViewMovers;
		std::vector<std::shared_ptr<const Plan>> unsampled;
		std::vector<ShadingItem> unsampledShading;
		std::vector<ShadingFieldValue> unsampledFieldValues;
		// By sampling job: the plans it applies, held until it is done. Game half.
		std::deque<std::pair<std::uint64_t, std::shared_ptr<const Plan>>> plans;
		// The render's upload job: its sequence is the GPU's frame wait value. Render thread.
		std::uint64_t seq = 0;
		bool kicked = false;
		// The sampling jobs, one per ticket. Game half.
		std::uint64_t sampleSeq = 0;
		std::atomic<std::uint64_t> sampleKicked{ 0 };
		// Sampling and upload jobs run one at a time on one chain, so the kept rows need no lock.
		std::atomic<std::uint64_t> chainDone{ 0 };
		ValuesChain chain;
		// The most object slots a sampling kick's shading rows held. perRender row sets' kicks get it with the upload.
		std::atomic<std::uint64_t> shadingSlots{ 0 };
		// Chain: the floors the last upload opened its builds at. Applying staged tickets outside an upload opens the drawn builds at them. Floors
		// only rise, so an older one trims less and stays safe.
		std::array<std::optional<std::uint64_t>, kBuiltInPools> drawnFloors;
		std::uint64_t pendingSampleUs = 0;  // chain: the sampling time since the last upload
		bool unavailableLogged = false;

		// The sampled rows: what the newest sampling job read. Only the sampling jobs read and write them. Each job stages what it
		// changed for the uploads (Staged), so a render never sends a later ticket's rows than its own.
		KeptWholeArray<BindlessPlacement> rows;
		KeptWholeArray<PaletteRow> palettes;
		KeptWholeArray<BindlessShading> shading;
		// The render's views of the drawn rows, taken by its upload job before done. The render thread reads them once done reaches seq and lets
		// them go at EndFrame; the next upload job replaces them only after the next Kick.
		org::async::KeptElements<BindlessPlacement> renderRows;
		org::async::KeptElements<PaletteRow> renderPalettes;
		org::async::KeptElements<BindlessShading> renderShading;
		// A registered row set's producer reads its frame's publication only while its Kick is the newest.
		std::atomic<std::uint64_t> kickedSeq{ 0 };
		std::vector<std::uint8_t> listed;
		std::vector<std::uint8_t> blockListed;
		std::vector<std::uint8_t> shadingListed;
		// Written slots whose previous transform still differs from the current. Resampled until equal.
		std::vector<Plan::Item> settling;
		// The actor family: written items under an actor that are not movers (a guard's shield and its symbol, which follow
		// the body and stay listed while it moves) are keyed under the actor while listed, so its records hold them. The item holds its
		// geometry while keyed. Geometries under no actor are kept with a null actor so the owner walk runs once.
		struct WrittenItem
		{
			Plan::Item item;
			const void* actor = nullptr;
			RE::FormID actorID = 0;
			std::uint64_t listedAt = 0;  // the sampling job that last listed it
		};
		ankerl::unordered_dense::map<const void*, WrittenItem> writtenItems;
		std::uint64_t writtenJobs = 0;
		static constexpr std::uint64_t kWrittenKeepJobs = 120;  // an item not listed for this many jobs leaves
		void ClearWrittenItems();
		/** @brief Lets go of the written slots' and settling items. Their rows' owners are released only by a new world's plan, so the world's end does it. */
		void ClearWrittenSlots();
		// Written items that are not movers, by slot, with their move keys: a key that names one makes it due again, so a static moved
		// in place (setpos, MoveTo, a Havok settle, 3D placed after its first sample) is sampled where it went. The newest plan's item
		// for the slot is held until a plan releases the slot's owner.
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
		// How the drawn rows take a staged row's previous transform. Natively a written row's previous is what the last render drew.
		enum RowPrevious : std::uint8_t
		{
			kKeepPrevious,     // no sample wrote the transform (a root's sun entry or fade node): keep the drawn row's previous
			kDrawnPrevious,    // a continued object: what the last upload drew
			kSampledPrevious,  // the sampled one: a new object, LOD, or guest
		};
		// By slot, written by the sampling job for the rows it writes. Staging moves them into the staged rows and clears them.
		std::vector<std::uint8_t> rowPrevious;
		// Which clock a written row's values step on, for the presentation blend. No clock: the
		// row has no actor or object record, and draws its newest value. A first-person member's row blends in the first-person
		// camera's space. The player's third-person rows and skins take the render's body turn (FrameCamera::PlayerBodyTurn).
		enum RowClock : std::uint8_t
		{
			kNoClock = 0,
			kMainClock = 1,
			kLaneClock = 2,
			kClockMask = 3,
			kFirstPersonRow = 4,
			kPlayerBody = 8,
		};
		static std::uint8_t RowClockOf(Simulation::Publication::Clock a_clock)
		{
			return a_clock == Simulation::Publication::Clock::Main ? kMainClock : kLaneClock;
		}
		/** @brief An actor record's clock, marked as the player's body for the player's record. */
		static std::uint8_t ActorClockOf(const WriterPublish::ActorRecord& a_record)
		{
			constexpr RE::FormID kPlayer = 0x14;
			return RowClockOf(a_record.clock) | (a_record.formID == kPlayer ? kPlayerBody : 0);
		}
		// By slot, beside rowPrevious, and moved and cleared with it.
		std::vector<std::uint8_t> rowClock;
		/** @brief The turn of a row under billboards, else null, and the palette block it gives the rows of too, else none. */
		struct RowTurn
		{
			PlacementRows::Turn turn;
			std::uint32_t block = kNoObjectSlot;

			RowTurn() = default;
			/** @brief For a row that owns the palette block of a_rows rows at a_offset. */
			RowTurn(PlacementRows::Turn a_turn, std::uint32_t a_offset, std::uint32_t a_rows) :
				turn(std::move(a_turn)), block(turn && a_rows && PlacementRows::TurnPaletteRows(*turn) == a_rows ? a_offset : kNoObjectSlot) {}
			bool operator==(const RowTurn& a_other) const { return block == a_other.block && PlacementRows::SameTurn(turn, a_other.turn); }
		};
		// By slot. The transform half of a row with a turn holds the unturned values.
		std::vector<RowTurn> rowTurn;
		std::vector<ScenePublish::SampledWrite> rowWrite;  // producer, by slot: the placement its owner's row was sampled from last
		static constexpr std::uint32_t kNotStaged = ~0u;
		/** @brief A palette block a sampling job wrote: whether its previous half is what was drawn (natively), and its clock. */
		struct StagedBlock
		{
			std::uint32_t offset = 0, rows = 0;
			bool drawnPrevious = false;
			std::uint8_t clock = kNoClock;
			std::shared_ptr<const WriterPublish::BonePivots> pivots;  // a bone each when known: what the blend turns its rows about
			// In its ticket (StageBlocks): its current half and its previous half in palettes, the latter kNotStaged when it is what was drawn,
			// and its first group in columns, kNotStaged for a block that does not blend.
			std::uint32_t current = 0, previous = kNotStaged, columns = kNotStaged;
		};
		/**
		 * @brief A class block a sampling job handed a copy for (PaletteRowsWrite::held): the render half expands it every render. A null
		 * copy drops the block's earlier one, so its rows are the sampled ones again.
		 */
		struct HeldBlock
		{
			std::uint32_t offset = 0, rows = 0;
			std::uint8_t paletteClass = 0;  // class index - 1
			bool firstPerson = false;
			std::shared_ptr<const void> copy;
		};
		/**
		 * @brief A first-person anchor: world = rotation x local + eye. A sample's is its game camera's rotation at the first-person eye
		 * (CameraSample::firstPersonEye), where the engine draws the first-person view from; a render's is its drawn camera's at its drawn
		 * first-person eye (FrameCamera::FirstPersonEye). Relative to it a member's place is its animation alone. The world camera is no
		 * anchor: running, the eye trails it by one update's step, which changes with every update's length.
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
		/** @brief A sampling job's sample times: its Main and Lane source seconds (0 unknown) and its snapshot's first-person anchor. */
		struct SampleTimes
		{
			std::array<double, Snapshot::PresentationClock::kClocks> clock{};
			BlendCamera camera;
			bool haveCamera = false;
		};
		/**
		 * @brief Who a slot's row or a palette block's rows belong to, by slot or by block offset. A row or block continues only for the
		 * same geometry and owner generation (Plan::Item's): a new owner starts from an explicit reset, with its previous value its current
		 * and no blend entry, and a new block draws nothing until its first good sample. A plan's release ends an owner, so an item that
		 * carries the released generation (or an older one) is stale.
		 */
		struct Owner
		{
			const void* geometry = nullptr;  // whose samples the rows hold; null for none
			std::uint64_t generation = 0;    // that owner's generation
			std::uint64_t released = 0;      // the newest generation a plan released here
			bool continues = false;          // its last sample was good and it did not leave the kept set since
		};
		std::vector<Owner> rowOwners, blockOwners;  // chain owned
		static bool Stale(const std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation)
		{
			return a_generation && a_at < a_owners.size() && a_generation <= a_owners[a_at].released;
		}
		/** @brief What taking a slot or block for an item found: whether the rows there are its own, and whether they continue its last good sample. */
		struct Claim
		{
			bool own = false, continued = false;
		};
		static Claim ClaimOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, const void* a_geometry, std::uint64_t a_generation);
		static void ReleaseOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation);
		/** @brief a_item left the kept set: its rows and block, while still its own, start anew at its next sample. */
		void Leave(const Plan::Item& a_item);
		/** @brief Blend entries the drawn rows end before a ticket's writes: a slot's, or every block entry overlapping a block's rows. */
		struct Retired
		{
			std::uint32_t first = 0, rows = 0;
			bool block = false;
		};
		std::vector<Retired> sampledRetired;     // the running job's
		std::vector<StagedBlock> sampledBlocks;  // the running job's
		std::vector<HeldBlock> sampledHeld;      // the running job's
		std::vector<std::pair<std::uint64_t, std::shared_ptr<const void>>> sampledFieldOwners;  // the running job's, null erases
		/**
		 * @brief What one sampling job changed in the sampled rows, kept until an upload of its ticket or a later one applies it to the
		 * drawn rows. The game half samples update n+1 while the render thread may still draw ticket n; staging keeps n+1's rows away
		 * from those renders, so a render draws its ticket's row set, with values blended to presentation time (BlendDrawn).
		 * The blend's tracks point at the samples here, which never change once staged: uses counts them. A ticket no track points at is
		 * filled again by a later job, in the same storage.
		 */
		struct Staged
		{
			std::uint64_t seq = 0;  // the sampling job's
			SampleTimes times;
			std::size_t rowCount = 0, paletteCount = 0, shadingCount = 0;  // the sampled arrays' sizes after it
			// (first, count). The palettes' hold what grew and the class blocks. The other blocks are in blocks.
			std::vector<std::pair<std::uint32_t, std::uint32_t>> rowRuns, paletteRuns, shadingRuns;
			Blend::PlainBuffer<BindlessPlacement> rows;
			std::vector<RowPrevious> rowModes;                     // by element of rows
			std::vector<std::uint8_t> rowClocks;                   // by element of rows
			std::vector<std::pair<std::uint32_t, RowTurn>> turns;  // the slots of rows with a turn, in its order
			Blend::PlainBuffer<PaletteRow> palettes;               // paletteRuns' rows, then the blocks'
			Blend::PlainBuffer<Blend::MatrixGroup> columns;        // the blending blocks' current halves, as the kernels read them
			Blend::PlainBuffer<BindlessShading> shading;
			std::vector<StagedBlock> blocks;
			std::vector<HeldBlock> held;
			std::vector<Retired> retired;  // applied before the ticket's rows
			std::vector<std::pair<std::uint64_t, std::shared_ptr<const void>>> fieldOwners;
			std::vector<Staged*>* spares = nullptr;  // spareTickets
			std::uint32_t uses = 0;                  // the tracks' samples in it
			bool open = false;                       // a job still fills or applies it
			bool folding = false;                    // FoldTickets copies its samples out
			void Clear();
		};
		std::deque<Staged*> staged;
		std::vector<std::unique_ptr<Staged>> tickets;  // every one: staged, pointed at or spare
		std::vector<Staged*> spareTickets;
		// Without renders the tracks keep their last samples, so each can hold another ticket. Past this many tickets the samples still
		// used move to one.
		static constexpr std::size_t kMaxTickets = 32;
		Staged& TakeTicket();
		/** @brief The job is done with a_ticket: it is spare once no track points at it. */
		void CloseTicket(Staged& a_ticket);
		void FoldTickets();
		/** @brief Puts sampledBlocks' rows in a_ticket, and the columns of those that may blend. */
		void StageBlocks(Staged& a_ticket);
		std::size_t stagedPaletteRows = 0;  // the last ticket's paletteCount
		// Tickets no upload took pile up only without renders. Past this many the oldest go to the drawn rows early.
		static constexpr std::size_t kMaxStaged = 8;
		void StageSampled(std::uint64_t a_seq, const SampleTimes& a_times);
		void ApplyStaged(std::uint64_t a_through);
		/**
		 * @brief Drops the moving-block entries whose rows overlap [a_offset, a_offset + a_rows).
		 * @param a_keepSame keeps an entry naming exactly this block (a continued owner).
		 */
		void EraseMovingBlocks(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame);
		/** @brief Sorts and dedupes the moving lists. Forced applies without uploads would grow them for the whole pause. */
		void DedupeMoving();
		void ApplyOne(Staged& a_staged, bool a_native);
		void OpenDrawnBuilds(const std::array<std::optional<std::uint64_t>, kBuiltInPools>& a_floors);
		// The rows uploads send: the staged tickets applied in order, never past the uploading render's ticket. Natively every previous
		// value is what the last upload drew. Chain owned.
		struct Drawn
		{
			KeptWholeArray<BindlessPlacement> rows;
			KeptWholeArray<PaletteRow> palettes;
			KeptWholeArray<BindlessShading> shading;
			// The sampling job whose staging last wrote each slot and palette block. Applied after the last upload means not drawn yet:
			// then the row's previous already holds what was drawn.
			std::vector<std::uint64_t> rowSerial, blockSerial;
			std::uint64_t applied = 0;   // the newest sampling job applied
			std::uint64_t uploaded = 0;  // the newest applied when the last upload sent
			// Slots and palette blocks (offset, rows) applied moving. The next upload draws them; the one after draws them still unless
			// a newer ticket wrote them again.
			std::vector<std::uint32_t> moving, drawnMoving;
			std::vector<std::pair<std::uint32_t, std::uint32_t>> movingBlocks, drawnMovingBlocks;
		} drawn;
		std::atomic<std::uint64_t> stillRows{ 0 }, stillBlocks{ 0 }, staleBlocks{ 0 }, aheadUploads{ 0 }, heldBack{ 0 };
		// The class blocks the render half expands, by block offset: the newest applied ticket's copy, and the copy and camera the drawn
		// rows were last expanded from. Chain owned.
		struct HeldEntry
		{
			std::uint32_t rows = 0;
			std::uint8_t paletteClass = 0;
			bool firstPerson = false;
			std::shared_ptr<const void> copy;
			// The copy the drawn rows were expanded from, null when they hold none. Held, so no newer copy can take its address.
			std::shared_ptr<const void> expanded;
			std::uint32_t liveRows = 0;  // after an expansion, the rows past which the drawn rows are zero
		};
		std::map<std::uint32_t, HeldEntry> heldBlocks;
		Api::PaletteRowsCamera heldCamera;  // the camera of the last expansion
		std::vector<Api::PaletteRowsExpandWrite> heldWrites;
		static constexpr std::size_t kExpandGrain = 32;  // blocks per expand call once a render's expansion fans out
		std::vector<std::uint32_t> heldOffsets;
		std::atomic<std::uint64_t> heldExpanded{ 0 }, heldExpandedRows{ 0 }, heldSkipped{ 0 }, heldRepeats{ 0 }, heldUs{ 0 };
		/** @brief Drops the held class blocks whose rows overlap [a_offset, a_offset + a_rows), except, with a_keepSame, one at a_offset with a_rows rows. */
		void EraseHeld(std::uint32_t a_offset, std::uint32_t a_rows, bool a_keepSame);
		// Uploads: field values held for a pool row past the frame's version, and rows past their version, summed over uploads.
		std::atomic<std::uint64_t> fieldsHeld{ 0 }, rowsPastVersion{ 0 };
		void DrawStill();

		// The presentation blend. Native, with Motion Interpolation on. Chain owned.
		// A row or palette block applied with its previous value taken from what was drawn, and with a clock, gets a track: up to three timed
		// samples in the tickets. Each upload draws the pair around its presentation time, lerped. The drawn arrays hold what the last
		// upload drew, so while a thing has a track no ticket writes its blended values there: the blend replaces them and makes them the
		// previous ones. A track leaves once the newest sample was drawn twice (previous == current).
		/** @brief A sample in a ticket. The tracks that hold one count it. */
		struct InTicket
		{
			Staged* ticket = nullptr;
			std::uint32_t at = 0;                // in the ticket's rows or palettes
			std::uint32_t columns = kNotStaged;  // a block's, in the ticket's columns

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
			std::uint32_t first = 0, numbers = 0;  // its slot, 1
		};
		struct BlockTrack : Blend::Track<InTicket>
		{
			std::uint32_t first = 0, numbers = 0;  // its offset and rows
			// Each bone's pivot (WriterPublish::BonePivots), a bone each matrix. Without them a matrix turns about its own origin, which for a
			// palette row is the skin's: a bone far from it moves off the line between its samples.
			std::shared_ptr<const WriterPublish::BonePivots> pivots;
		};
		/** @brief The matrices of a row's turn: the first in world space, the others in the row's. */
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
			std::vector<float> drawn;  // what the last upload drew
		};
		Blend::TrackList<RowTrack> rowBlends;
		Blend::TrackList<BlockTrack> blockBlends;                           // by every palette row a block covers
		ankerl::unordered_dense::map<std::uint32_t, TurnTrack> turnBlends;  // by slot
		/** @brief The track of the block of a_rows rows at a_offset, or null. */
		const BlockTrack* BlockTrackOf(std::uint32_t a_offset, std::uint32_t a_rows) const
		{
			const auto* track = blockBlends.Find(a_offset);
			return track && track->first == a_offset && track->numbers == a_rows && track->count ? track : nullptr;
		}
		std::uint64_t blendEpoch = 0;
		// The newest applied tickets' sample times on each clock, the time before it (a still row's last value holds until then), and
		// the newest applied ticket's first-person anchor (first-person rows are placed by it when a render has no drawn eye).
		std::array<double, Snapshot::PresentationClock::kClocks> appliedTime{}, appliedBefore{};
		BlendCamera appliedCamera, appliedCameraBefore;
		std::vector<std::uint64_t> blendRedo;
		std::atomic<std::uint64_t> blendRows{ 0 }, blendBlocks{ 0 }, blendMade{ 0 }, blendBreaks{ 0 }, blendUs{ 0 };
		/** @brief What ApplyOne's steps share. */
		struct Applying
		{
			Staged& ticket;
			bool native = false, blend = false;
			std::size_t heldRows = 0;
			Staged* made = nullptr;  // the samples made while applying: what was drawn, held until the clock's previous sample
			/** @brief Whether a value with a_clock gets a track. */
			bool Blends(std::uint8_t a_clock) const;
			/** @brief The sample's anchor for a first-person member, else null. */
			const BlendCamera* CameraOf(std::uint8_t a_clock) const { return a_clock & kFirstPersonRow ? &ticket.times.camera : nullptr; }
		};
		Staged& MadeTicket(Applying& a_applying);
		/** @brief The sample time of a_clock before the ticket being applied, when it is one the drawn value can hold until; else 0. */
		double HeldUntil(const Applying& a_applying, std::uint8_t a_clock) const;
		void NoteApplied(const Applying& a_applying);
		void ApplyRetired(const Staged& a_staged);
		void ApplyRows(Applying& a_applying);
		/** @brief The turn of a row under billboards. */
		void ApplyTurn(const Applying& a_applying, std::uint32_t a_slot, std::uint8_t a_clock, RowPrevious a_mode, const RowTurn& a_turn);
		/** @brief The next sample of a row, which is the ticket's a_at. a_held: the drawn row. */
		void PushRow(Applying& a_applying, std::uint32_t a_slot, std::size_t a_at, RowPrevious a_mode, BindlessPlacement& a_held);
		void ApplyBlocks(Applying& a_applying);
		/** @brief The next sample of a block. a_current: its drawn rows. */
		void PushBlock(Applying& a_applying, const StagedBlock& a_block, const float* a_current);
		void ApplyHeld(const Staged& a_staged);
		/** @brief Whether the last upload did not send what a ticket wrote with a_serial. */
		bool NotDrawnSince(std::uint64_t a_serial) const { return a_serial > drawn.uploaded; }
		struct Job;
		struct Newest;
		/** @brief What the blend's steps share. */
		struct Blending
		{
			const Job& job;
			const Blend::Kernels& kernels;
			const BlendCamera& place;
			bool reset = false;      // a cut, a teleport, a load, a pause: every track draws its newest sample
			bool bodyTurns = false;  // the player's body turns with the drawn camera's stepped look input (FrameCamera::PlayerBodyTurn)
			Blend::Heading bodyTurn;
			Newest* newest = nullptr;

			bool Turns(std::uint8_t a_clock) const { return bodyTurns && (a_clock & kPlayerBody); }
			/** @brief What a_track draws now. */
			template <class S>
			Blend::Drawn At(Blend::Track<S>& a_track) const;
		};
		struct RowBatch;
		void BlendRows(const Blending& a_blending);
		void FlushRows(RowBatch& a_batch, const Blend::Kernels& a_kernels);
		/** @brief One row by the scalar reference: a first-person member's, or the player's body while it turns. */
		static void RowValue(const Blending& a_blending, const RowTrack& a_track, const Blend::Drawn& a_drawn, float (&a_out)[Blend::kRowBlendWidth]);
		void BlendBlocks(const Blending& a_blending);
		/** @brief The matrices of a block the kernel left, by the scalar reference. */
		void RedoMatrices(const Blending& a_blending, const BlockTrack& a_track, const Blend::Drawn& a_drawn, float* a_current) const;
		void BlendTurns(const Blending& a_blending);
		// The drawn rows under billboards. Each upload turns them to its render's camera (TurnDrawn), with or without a new sample.
		struct Turned
		{
			PlacementRows::Turn turn;  // the newest applied ticket's
			std::uint32_t block = kNoObjectSlot;  // RowTurn's
			bool changed = true;       // it is another one than the last upload turned
			bool drawn = false;        // an upload sent world
			float world[12]{}, bound[4]{};
			std::vector<PaletteRow> palette;  // the block's, as world
		};
		ankerl::unordered_dense::map<std::uint32_t, Turned> turnedRows;  // by slot
		Api::PaletteRowsCamera turnCamera;                               // the camera of the last turn
		std::atomic<std::uint64_t> turnRows{ 0 }, turnComputed{ 0 }, turnUs{ 0 }, turnMaxUs{ 0 };
		void EraseTurned(std::uint32_t a_slot)
		{
			turnedRows.erase(a_slot);
			turnBlends.erase(a_slot);
		}
		// Diagnostics: the newest samples of the blended rows and blocks, for comparisons against the engine (CaptureParity,
		// FrameAudit). Made by uploads only while asked.
		struct Newest
		{
			ankerl::unordered_dense::map<std::uint32_t, std::array<float, 12>> worlds;               // by slot
			ankerl::unordered_dense::map<std::uint32_t, std::vector<PaletteRow>> blocks;             // by block offset: the current half
		};
		std::atomic<bool> newestWanted{ false };
		std::shared_ptr<const Newest> newest, renderNewest;
		std::vector<std::array<float, 4>> lastSphere;
		std::vector<std::uint64_t> sphereSeq;
		std::atomic<bool> spheresWanted{ false };
		::RenderGraph::Frame::LatestSlot<Direct::SnapshotSpheres, ::RenderGraph::Frame::WholeValue> spheresSlot;
		std::atomic<bool> streamSpheresWanted{ false };
		::RenderGraph::Frame::LatestSlot<Direct::SnapshotSpheres, ::RenderGraph::Frame::WholeValue> streamSpheresSlot;
		std::atomic<bool> raySpheresWanted{ false };
		::RenderGraph::Frame::LatestSlot<Direct::SnapshotSpheres, ::RenderGraph::Frame::WholeValue> raySpheresSlot;

		// The moved-only sampling. Plans are applied in order as deltas onto kept movers and roots, indexed by move key.
		// Each keeps engine references that go to the render thread when it leaves.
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
		// What the chain's turns hold, as the last turn left it: kept movers and roots, written slots and items, settling items. Only the
		// chain may read the sets themselves, so the holder table reads this.
		std::atomic<std::size_t> chainHeld{ 0 };
		struct Keyed
		{
			std::vector<std::uint32_t> movers, roots;
		};
		ankerl::unordered_dense::map<const void*, Keyed> keyIndex;
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::uint32_t>> slotRoots;
		// Movers due every frame: palette rows class items.
		std::vector<std::uint32_t> everyFrameMovers;
		std::vector<std::uint32_t> newMovers, newRoots;  // due once
		std::atomic<std::uint64_t> plansApplied{ 0 }, planResets{ 0 }, planItems{ 0 };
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
		std::vector<const void*> drainedKeys;
		std::vector<const void*> lastKeys;  // the gate is this frame or the last
		// Keys due at the next producer, because their sample changed a row and must settle.
		std::vector<const void*> owedKeys;
		// The simulation lane's NPC generation of the last sampling job when it was a main-only pass's, else 0. Two main-only
		// jobs of one generation have no lane step between them, so only the player can have changed.
		Snapshot::LaneStep lastMainOnlyGeneration;
		// Each actor's record the last job saw, so a newly sealed record makes the actor's movers due.
		std::uint64_t actorsVersionSeen = 0;
		std::uint64_t objectsVersionSeen = 0;  // the last object table the producer marked movers from
		std::uint64_t sceneSeen = 0;           // the last scene table the producer marked rows from
		// The kept set changed since the scene family was handed it.
		bool keptChanged = true;
		void HandKeptSet();
		ankerl::unordered_dense::map<const void*, std::uint64_t> actorSeqSeen;
		bool OwnedByPlayer(const RE::NiAVObject* a_object) const;
		std::vector<std::uint8_t> moverDue, rootDue;
		std::vector<std::uint32_t> dueMovers, dueRoots;
		// The third-person root the last sampling job hid (FrameGlobals::thirdPersonHidden), null for none. A change resamples its movers.
		const void* hiddenRoot = nullptr;
		std::vector<const void*> watchedList;
		ankerl::unordered_dense::set<const void*> watchedPartitions;
		std::atomic<std::uint64_t> done{ 0 };
		// The scatter's declaration of the frame wait, made on first use.
		std::shared_ptr<org::VersionedBuffer> frameWaitBuffer;
		std::once_flag frameWaitBufferMade;
		std::atomic<std::uint64_t> sampledSeq{ 0 };
		// The newest sampling job applied to the drawn rows by an upload that held no field back (HoldFields). Uploads never go back to
		// an older ticket's rows.
		std::atomic<std::uint64_t> settledSample{ 0 };
		void MarkSampled(std::uint64_t a_seq) { sampledSeq.store(a_seq, std::memory_order_release); }

		// Since the last report.
		std::atomic<std::uint64_t> frames{ 0 }, sampled{ 0 }, rowsChanged{ 0 }, skins{ 0 }, paletteRowsChanged{ 0 }, shadingSampled{ 0 }, shadingChanged{ 0 },
			wetnessChanged{ 0 }, unplannedSkins{ 0 }, waitingSkins{ 0 }, runs{ 0 }, bytes{ 0 }, failures{ 0 }, settled{ 0 }, seeded{ 0 };
		std::atomic<std::uint64_t> movers{ 0 }, moversDue{ 0 }, roots{ 0 }, rootsDue{ 0 }, moveKeys{ 0 }, moveNodes{ 0 }, npcSettlesSkipped{ 0 };
		std::atomic<std::uint64_t> sampleUs{ 0 }, uploadUs{ 0 }, maxTotalUs{ 0 };
		std::atomic<std::uint64_t> stagingReserved{ 0 }, stagingWriteUs{ 0 }, wholeResends{ 0 }, overflowUploads{ 0 }, fullReservations{ 0 };
		// The scatter's staging. Each upload has a region of its own, sized for the recent uploads, and Kick lends it an overflow
		// region, which holds any upload, when one is free: no earlier upload may still use it. Otherwise its own region holds any
		// upload. One overflow region was busy for the frames its upload took on the GPU, so in a burst of large uploads most
		// frames reserved the whole bound (tens of MB) in their own regions, and the arena made and freed chunks of that size
		// as bursts came and went. A slot per frame in flight keeps one free.
		// Each staging area is split in regions of at most FrameValuesScatter::kStagingPartBytes (StagingParts).
		// Render thread: each slot's regions, the upload it is lent to, and the retirement point the GPU must pass before it is
		// written again.
		static constexpr std::size_t kOverflowSlots = 4;
		struct OverflowSlot
		{
			RenderGraph::Staging region;
			StagingParts parts;
			FrameValuesScatter::Layout layout;
			std::uint64_t lentTo = 0, busyUntil = 0;
			// Chain: the upload that wrote the region last.
			std::atomic<std::uint64_t> usedBy{ 0 };
		};
		std::array<OverflowSlot, kOverflowSlots> overflowSlots;
		// Render thread: the kicks in the current window of upload needs, and the last window's peaks.
		std::uint32_t needWindowKicks = 0;
		// The step whose next step's chunks were last asked for ahead, so each step asks once.
		std::uint64_t prewarmedStep = 0;
		// The step the own staging takes (StagingStep), and the kicks in a row that needed a lower one.
		std::uint64_t stagingStep = 0;
		std::uint32_t lowerStepKicks = 0;
		std::uint64_t needDataLast = 0, needEntriesLast = 0;
		// Chain: this window's peak need.
		std::atomic<std::uint64_t> needData{ 0 }, needEntries{ 0 };
		std::atomic<std::uint64_t> overflowSize{ 0 };  // the overflow regions' bytes, for the report

		/** @brief A first-person member's rows and palettes, sampled at Kick before Main::Draw moves the skeleton into its root's space. */
		struct RootViewSample
		{
			std::uint32_t slot = kNoObjectSlot, layerSlot = kNoObjectSlot, boneOffset = 0, boneRows = 0;
			std::uint64_t slotGeneration = 0, layerGeneration = 0, blockGeneration = 0;  // the item's owner generations
			const void* geometry = nullptr;
			PlacementRows::Turn turn;
			BindlessPlacement row{}, layer{};
			// The palette, boneRows rows each when sampled. Empty when the live sample failed.
			std::vector<PaletteRow> current, previous;
			std::shared_ptr<const WriterPublish::BonePivots> pivots;  // its skin's, when read
		};

		// Main thread: the first-person skins' bone pivots of the last SampleRootViews, by geometry, which the next shares while unchanged.
		ankerl::unordered_dense::map<const void*, std::shared_ptr<const WriterPublish::BonePivots>> rootViewPivots;

		struct Job
		{
			bool upload = false;      // the render's upload job, else a ticket's sampling job
			std::uint64_t chain = 0;  // its place on the chain
			std::uint64_t seq = 0;    // the upload's frame wait value, or the sampling job's own sequence
			std::uint64_t ticketSample = 0;  // an upload's: its ticket's sampling job, the newest staged ticket it may apply
			std::int64_t kickNs = 0, dispatchNs = 0;  // an upload's, for the stall probe
			const Plan* plan = nullptr;
			std::uint64_t planSerial = 0;
			std::vector<const Plan*> written;
			std::vector<ShadingItem> shadingItems;
			std::vector<ShadingFieldValue> fieldValues;
			std::shared_ptr<ResourceOwners> fieldResources;
			// Shading rows cover the plan's slots or the newest slot an item names. A slot can bind before a plan covers it, and a dropped
			// item is never named again, so its row would stay zero.
			std::size_t shadingSlots = 0;
			std::shared_ptr<const FrameGlobals> globals;
			// A main-only pass of the decoupled simulation lane, and the lane's NPC generation then (0 otherwise).
			bool mainOnly = false;
			Snapshot::LaneStep npcGeneration;
			// The simulation publication's step the ticket's snapshot took.
			std::shared_ptr<const Simulation::Publication::Step> sim;
			// The job's scene table, set before it is dispatched (ValuesChain::Condition::Table). Null for an upload.
			std::shared_ptr<const ScenePublish::SceneTable> scene;
			// A sampling job's sample times (its snapshot's capture time, its step's lane time) for the presentation blend.
			SampleTimes times;
			// An upload's presentation values: its render's (PresentationClock::Current at Kick).
			Snapshot::PresentationClock::Frame present;
			// An upload's render's first-person anchor (Snapshot::FrameCamera::FirstPersonEye at Kick), which places the first-person
			// members where its first-person view draws from.
			BlendCamera place;
			bool havePlace = false;
			// An upload's render's drawn main camera for the held class blocks (Snapshot::FrameCamera::View at Kick, native only).
			Api::PaletteRowsCamera drawnCamera;
			// An upload's render's turn of the player's body (Snapshot::FrameCamera::PlayerBodyTurn at Kick).
			Snapshot::FrameCamera::BodyTurn bodyTurn;
			// An upload's: the adopted versions it writes, its scatter header, and whether the last upload's scatter ran.
			FrameValueTargets targets;
			// The upload's own staging (the header, then its table and rows) and the overflow staging Kick lent it, or null. Each
			// holds its regions (AcquireParts), and points at the first: the header's and the table's.
			RenderGraph::Staging header, overflow;
			StagingParts headerParts, overflowParts;
			FrameValuesScatter::Layout layout, overflowLayout;
			std::size_t overflowSlot = 0;  // the slot of the lent overflow region
			bool lastScattered = false;
			// An upload's: the CullFrame the render thread told its sites this job publishes.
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
			std::shared_ptr<Direct::ForwardRows> forwardRows;  // the frame slot's, let go of once filled
			std::shared_ptr<const LatePoses::FramePlan> latePlan;
			std::shared_ptr<OnceGate> changesReady;  // drawnChanges are this upload's. Null while nobody asks for them.
		};
		// Which drawn rows the uploads changed. The upload jobs write it. The render thread may read it from the gate's opening to its next Kick.
		DrawnChanges drawnChanges;
		bool changesWanted = false;               // render thread
		std::shared_ptr<OnceGate> changesReady;  // likewise, the last kick's
		void FollowChanges(const Job& a_job);
		/** @brief After a failed upload. */
		void LoseChanges(const Job& a_job);
		// The late copies' rows and the ranges they overrode in the last send. The next build marks those ranges changed.
		LatePoses::Rows lateRows;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> lateDirtyPlacements, lateDirtyPalettes;
		std::vector<org::StreamingUploadRange> overrideRanges, splicedRanges;
		void BuildLateRows(const Job& a_job);
		void MarkLateDirty();
		struct Listed
		{
			const Plan::Item* item;
			bool palette;
			bool settles = false;
			bool mover = false;  // due again next frame when its sample changed something
			bool continued = false;         // the slot's row continues its owner's last good sample
			bool paletteContinued = false;  // the palette block too
			bool own = false;               // the slot's row holds its owner's samples (it may have left and returned since)
			bool paletteOwn = false;        // the palette block too
		};
		void KeyWrittenItems(const std::vector<Listed>& a_items);
		static constexpr std::size_t kSampleGrain = 64;
		// A particle system item also counts its rows, so one with 100 particles costs about 20 plain items.
		static constexpr std::size_t kSampleChunkCost = 64;
		static constexpr std::size_t kSampleRowsPerUnit = 24;
		// Per chunk, marked afterwards because the journals are single-threaded.
		struct Changed
		{
			std::vector<std::uint32_t> slots;
			std::vector<std::pair<std::uint32_t, std::uint32_t>> paletteRuns;  // the class blocks' (first row, rows)
			std::vector<const Plan::Item*> settling;
			std::vector<const void*> owed;
			std::vector<StagedBlock> blocks;
			std::vector<HeldBlock> held;
			// Rows and palette blocks with no good sample this time: their next good one starts anew.
			std::vector<std::uint32_t> unsampledSlots, unsampledBlocks;
			std::uint64_t skins = 0, unplannedSkins = 0, waitingSkins = 0;
			void Clear()
			{
				slots.clear();
				paletteRuns.clear();
				settling.clear();
				owed.clear();
				blocks.clear();
				held.clear();
				unsampledSlots.clear();
				unsampledBlocks.clear();
				skins = unplannedSkins = waitingSkins = 0;
			}
		};
		// Producer scratch kept across frames so nothing allocates per frame once grown.
		std::vector<Listed> sampleItems;
		std::vector<Changed> sampleChanged;
		std::vector<std::size_t> sampleBounds;
		std::vector<const ShadingItem*> shadingItemsScratch;
		std::vector<org::StreamingUploadRange> uploadRanges;
		// Written from many threads after the one Mutable() call each.
		struct SampleOut
		{
			std::vector<BindlessPlacement>& out;
			std::vector<PaletteRow>& paletteOut;
			std::vector<std::uint8_t>& rowPrevious;  // Impl::rowPrevious
			std::vector<std::uint8_t>& rowClock;     // Impl::rowClock
			std::vector<RowTurn>& rowTurn;           // Impl::rowTurn
			std::vector<ScenePublish::SampledWrite>& rowWrite;  // Impl::rowWrite
			bool native = false;  // the drawn rows take previous values from what was drawn
			const void* hiddenRoot = nullptr;  // the ticket hides the rows under this node (kHiddenBoundRadius)
			const WriterPublish::ActorTable* actors = nullptr;    // the actors' rows and palettes, of the job's step
			const WriterPublish::ObjectTable* objects = nullptr;  // other movers' rows, of the job's step
			const ScenePublish::SceneTable& scene;                // the job's table, for what no actor or object record has
			// The skin partitions RaceMenu is copying (SkinPartitionWatch): only an item holding one checks its skin for a swap.
			const ankerl::unordered_dense::set<const void*>* watched = nullptr;
		};
		/**
		 * @brief Writes a skin's palette block if it changes: a_current and a_previous. Lists the block in a_blocks with its clock, natively
		 * with a continued block's previous half to come from what was drawn. A block that is not a_own's yet (a new owner) is listed even
		 * when its sampled rows match: the drawn rows can hold a class block's last expansion, which the sampled rows never do. Returns
		 * whether it listed the block.
		 */
		static bool WritePalette(const SampleOut& a_out, std::uint32_t a_offset, std::uint32_t a_rows, bool a_own, bool a_continued, std::uint8_t a_clock, const void* a_current,
			const void* a_previous, std::vector<StagedBlock>& a_blocks,
			const std::shared_ptr<const WriterPublish::BonePivots>& a_pivots = {});
		struct PaletteRun
		{
			const Extensions::PaletteRowsEntry* entry = nullptr;
			std::vector<Api::PaletteRowsItem> items;
		};
		using PaletteRuns = std::array<PaletteRun, Api::kPaletteRowsClasses>;
		struct Deferred
		{
			const Listed* listed = nullptr;
			std::size_t slotsAt = 0, paletteRunsAt = 0, owedAt = 0;
			std::uint32_t paletteClass = 0, write = 0, paletteAt = 0;
			void* state = nullptr;
			bool layerChanged = false;
			bool renderExpands = false;  // its write could hand a copy (PaletteRowsChunk::renderExpands)
			bool hidden = false;         // under the ticket's hidden root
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
		void ListItem(const Plan::Item& a_item, bool a_settles, bool a_mover, std::size_t a_rows, std::size_t a_blocks, std::vector<Listed>& a_items);
		void MarkSampledRoots();
		void ApplyRootViewSamples(const Job& a_job, const SampleOut& a_out, std::uint64_t& a_marked, std::uint64_t& a_paletteMarked);
		static void SampleBounds(const std::vector<Listed>& a_items, std::vector<std::size_t>& a_bounds);
		void SampleItems(const Job& a_job, const std::vector<Listed>& a_items, const SampleOut& a_out, std::vector<Changed>& a_changed);
		static void BeginPaletteRuns(const Job& a_job, const std::vector<Listed>& a_items, PaletteRuns& a_runs);
		static void SampleChunk(const Job& a_job, const std::vector<Listed>& a_items, const PaletteRuns& a_runs, std::size_t a_begin, std::size_t a_end,
			const SampleOut& a_out, Changed& a_mine);
		static void SampleListed(const Listed& a_listed, const PaletteRuns& a_runs, const SampleOut& a_out, Changed& a_mine, ItemScratch& a_scratch);
		static Deferred& Defer(const Listed& a_listed, std::uint32_t a_class, const Api::PaletteRowsItem& a_classItem, ItemScratch& a_scratch);
		static void WriteDeferred(const Job& a_job, const PaletteRuns& a_runs, DeferredChunk& a_deferred);
		static void FinishDeferred(const SampleOut& a_out, Changed& a_mine, DeferredChunk& a_deferred);
		static bool SamplePalette(const Plan::Item& a_item, bool a_continued, bool a_own, const SampleOut& a_out, Changed& a_mine,
			const WriterPublish::ActorGeometry* a_published, const WriterPublish::ActorRecord* a_record);
		/**
		 * @brief A palette block with no good sample this time: its next good one starts anew. A block that is not a_own's yet (a new
		 * owner) is zeroed so it draws nothing, as a new row does, rather than its last owner's rows. Returns whether it wrote.
		 */
		static bool UnsampledPalette(const Plan::Item& a_item, bool a_own, const SampleOut& a_out, Changed& a_mine);
		void SampleRoots(const SampleOut& a_out, std::vector<std::vector<std::uint32_t>>& a_rootChanged);
		void MarkSampled(const std::vector<Changed>& a_changed, const std::vector<std::vector<std::uint32_t>>& a_rootChanged, std::uint64_t& a_marked,
			std::uint64_t& a_paletteMarked);
		// Game half: the frame starts of the game-side row sets (a_perRender false) or of the perRender row sets.
		static void FrameStartRegistered(const std::shared_ptr<const FrameGlobals>& a_globals, bool a_perRender);
		void ApplyRootViewPlans(const std::vector<std::shared_ptr<const Plan>>& a_plans);
		void QueuePlans(std::vector<std::shared_ptr<const Plan>>& a_plans);
		void MakeRegistered();
		void KickRegistered(Job& a_job, const FrameGlobals* a_globals, bool a_perRender);
		void SampleRootViews(const std::vector<std::shared_ptr<const Plan>>& a_plans, const SetSnapshot& a_claims, std::vector<RootViewSample>& a_out);
		void WaitTurn(std::uint64_t a_chain);
		void EndTurn(std::uint64_t a_chain);
		// The job's copy group place ends once its engine reads are done, before its own bookkeeping.
		void RunSample(Job& a_job, Snapshot::CopyGroup::Member& a_member);
		void RunUpload(Job& a_job);
		// Chain: the running upload's record for the stall probe, and when its last step ended (0 with the probe off).
		StallProbe::ValuesJob probed;
		std::int64_t probedAt = 0;
		/** @brief The time since the last step's end goes to a_step. */
		void EndStep(StallProbe::ValuesStep a_step)
		{
			if (probedAt) {
				const auto now = StallProbe::ClockNs();
				probed.stepNs[static_cast<std::size_t>(a_step)] += now - std::exchange(probedAt, now);
			}
		}
		void BeginProbe(const Job& a_job);
		void EndProbe();
		/** @brief The upload's perRender row sets' samples: the one that starts the culls, or the others. */
		void SampleRenderSide(const Job& a_job, bool a_startsCulls);
		/** @brief The upload's blend step: each blend entry's row or block drawn at the render's presentation time. After DrawStill. */
		void BlendDrawn(const Job& a_job);
		/** @brief The upload's last step on the rows: each one under billboards, and its skin's palette, turned to the render's drawn camera. After BlendDrawn. */
		void TurnDrawn(const Job& a_job);
		/**
		 * @brief Native, once per render, after the blend step: every held class block's rows expanded from its copy with the render's
		 * drawn camera. A block whose copy and camera are those of its last expansion keeps its rows. a_repeat: the render applied no
		 * new ticket.
		 */
		void ExpandHeld(const Job& a_job, bool a_repeat);
		/** @brief A kicked sampling job, dispatched once its copy group has started and the chain reaches it. */
		struct PendingSample
		{
			Job job;
			std::uint64_t snapshotId = 0;
			std::int64_t dispatchNs = 0;  // the stall probe's parts: when the chain dispatched it
			Snapshot::CopyGroup::Member member;  // the job's place in its copy group, released once it read the engine
		};
		void RunPendingSample(PendingSample& a_pending);
		void Sample(const Job& a_job);
		void ApplyPlans(const Job& a_job);
		void TrackSphere(std::uint64_t a_seq, std::uint32_t a_slot, const BindlessPlacement& a_row);
		void PostSnapshotSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out);
		static void StoreLiveSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out);
		/** @brief The stall probe's presentation measurement: the watched bodies' positions and headings as upload a_seq draws them. */
		void MeasureDrawnBodies(std::uint64_t a_seq, const std::vector<PaletteRow>& a_palettes) const;
		/** @brief The pose watch: how far apart the player's skins draw the bones they share (PoseWatch::OnSkinSeams). */
		void MeasureSkinSeams(const std::vector<PaletteRow>& a_palettes) const;
		/** @brief Announces the palettes this upload draws (Observe/PoseEvents.h), each read on demand with its blend's samples. */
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
		/** @brief Gathers every buffer's pieces and writes them into the job's staging. Sends every version whole when the runs do not fit. */
		void Upload(const Job& a_job);
		/** @brief Every buffer's pieces for the scatter, in send order. */
		void GatherAll(const Job& a_job);
		// Chain. Set while an upload sends every version whole: its runs did not fit the table Kick sized.
		bool sendWhole = false;
		/** @brief The shading overrides of the held fields whose rows the job's versions lack. Releases the others. Drawn builds open. */
		void HoldFields(const Job& a_job, std::vector<org::StreamingUploadRange>& a_overrides);
		/** @brief A registered row set's send: Gather for a_pool's version, through the row set's emit. */
		void GatherPool(const Job& a_job, std::size_t a_pool, std::uint64_t a_contentEpoch, const void* a_view, Api::FrameRowSetProducer::EmitRowsFn a_emit);
		/** @brief The oldest content a_buffer's version holds, or nullopt when it is written whole next. */
		std::optional<std::uint64_t> HeldEpoch(const Job& a_job, std::size_t a_buffer) const;
		/**
		 * @brief The rows a_buffer's version lacks, as scatter pieces: changed since the confirmed upload, or every row on a new version.
		 * Nothing past the version's units. a_overrides are sorted, disjoint ranges sent instead of the rows there.
		 */
		template <class T>
		void Gather(const Job& a_job, FrameValueBuffer a_buffer, const KeptWholeArray<T>& a_rows, std::span<const org::StreamingUploadRange> a_overrides = {});
		std::uint64_t gathered = 0;  // chain: the buffers the running upload gathered, by bit
		/**
		 * @brief Copies the pieces into the job's staging and fills its header's chunk count. The gathered buffers' sends become pending.
		 * False, writing nothing, when the pieces do not fit the region Kick sized.
		 */
		bool WriteScatter(const Job& a_job);
		/** @brief What any upload to a_targets' scattered versions needs at most: table entries, and bytes of rows with their padding. */
		struct ScatterBound
		{
			std::uint64_t entries = 0, dataBytes = 0;
		};
		static ScatterBound FullBound(const FrameValueTargets& a_targets);
		/** @brief A table of a_entries from a_at (16-byte aligned), then a_dataBytes of rows. */
		static FrameValuesScatter::Layout LayoutAt(std::uint64_t a_at, std::uint64_t a_entries, std::uint64_t a_dataBytes);
		/**
		 * @brief Staging for a_layout with room for a_bytes in all: one region up to kStagingPartBytes, else regions of that size, the
		 * first holding the layout's header and table, the rest rows only. A first region that needs more for its header and table
		 * than a part holds is made that large. a_layout.dataBytes becomes the rows the regions hold whatever the chunks' sizes (a
		 * chunk never spans two regions). Returns a holder of every region that points at the first, and lists them in a_parts.
		 */
		static RenderGraph::Staging AcquireParts(std::string_view a_area, FrameValuesScatter::Layout& a_layout, std::uint64_t a_bytes,
			org::FrameArena::OversizeMemory a_memory, StagingParts& a_parts);
		/** @brief Render thread, at Kick. The upload's staging: its own region and the overflow region if lent. Together they hold any upload. */
		void ReserveStaging(Job& a_job);
		/** @brief The journals' floors for the drawn arrays: the oldest content a version holds. nullopt keeps nothing. */
		std::array<std::optional<std::uint64_t>, kBuiltInPools> DrawnFloors(const Job& a_job, bool a_lateCounted) const;
		/** @brief A sampling job's build of a sampled array. Its journal keeps only this build's changes, which staging reads. */
		template <class T>
		static void BeginSampledBuild(KeptWholeArray<T>& a_rows)
		{
			a_rows.BeginBuild(a_rows.ContentEpoch());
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
		const auto send = [](void* a_owner, std::size_t a_pool, std::size_t a_count, std::uint64_t a_contentEpoch, const void* a_view,
							  Api::FrameRowSetProducer::EmitRowsFn a_emit) {
			auto& [impl, job] = *static_cast<Owner*>(a_owner);
			if (const std::size_t b = kFrameValueBuffers + a_pool; b < job.targets.size() && a_count > job.targets[b].units)
				impl.rowsPastVersion += a_count - job.targets[b].units;
			impl.GatherPool(job, a_pool, a_contentEpoch, a_view, a_emit);
		};
		for (std::size_t i = 0; i < a_job.registered.size(); ++i) {
			const bool perRender = registered[i].entry->perRender;
			if ((a_pools == Pools::GameSide && perRender) || (a_pools == Pools::RenderSide && !perRender))
				continue;
			// A GPU-written row set has no sample or send.
			if (registered[i].entry->gpuWritten)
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
			producer.kickedSeq = a_job.upload ? &kickedSeq : &sampleKicked;
			producer.send = send;
			producer.owner = &owner;
			producer.pool = i;
			producer.seeded = &seeded;
			a_call(*registered[i].entry, producer);
		}
	}
}
