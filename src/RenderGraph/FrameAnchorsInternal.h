#pragma once

// Frame anchors: the state, types and helpers the FrameAnchors*.cpp files share. Only those files include it.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/SharedConstants.h"
#include "RenderGraph/Testing/GraphFrames.h"

#include <OpenRenderGraph/Host/EpochRecording.h>
#include <Render/PassExecutionContext.h>
#include <Render/RunRef.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace FrameAnchors
{
	namespace detail
	{
		using Segment = RenderGraphRuntime::Segment;

		constexpr std::uint32_t kAnchors = static_cast<std::uint32_t>(Anchor::Count);
		static_assert(static_cast<std::uint32_t>(Segment::Count) <= 64, "TakeSubmittedSegments holds one bit per segment");
		static_assert(kAnchors <= 32, "anchor masks are 32-bit");

		struct AnchorInfo
		{
			const char* name;
			bool late;  // may be the last graph work before an upscaler, frame generation or the present
		};

		inline constexpr std::array<AnchorInfo, kAnchors> kInfo{ {
			// Runs once per cubemap the engine renders.
			{ "ReflectionsPrepass", false },
			// Runs once per reflection face whose sky is drawn.
			{ "SkyReflections", false },
			{ "EarlyPrepass", false },
			{ "DepthDone", false },
			{ "Prepass", false },
			{ "Sky", false },
			{ "DeferredPasses", false },
			{ "DeferredComposite", false },
			{ "PostComposite", false },
			{ "PostProcessing", true },
			{ "Upscale", true },
			{ "Tonemap", true },
			{ "FrameGeneration", true },
			{ "Present", true },
			{ "Overlay", true },
			{ "HDROutput", true },
			{ "Capture", true },
			// Runs once per shadow map slice cleared.
			{ "EngineShadowClear", false },
			// Runs once per batch of the other engine clears.
			{ "EngineFrameClear", false },
			// Runs in Main::RenderDepth, FinishAccumulating and DeferredPasses.
			{ "EngineDepthCopy", false },
			// Runs once per Scaleform segment the graph draws, plus one per D3D11 part.
			{ "Interface", true },
			// Runs once per ImageSpace batch or effect call. ImageSpace.cpp's kScopeRuns has the counts.
			// Late because TAA or the upscaler can follow a batch inside the chain.
			{ "ImageSpace", true },
			// Runs a frame: the world's shadow masks, the water mask, the water, a menu scene's shadow masks and the screen blood.
			{ "EngineDraws", true },
			// Runs once per sun occlusion query, one a frame at most.
			{ "EngineQueries", false },
			// Runs once, at the VL blur call in RenderWorldPostProcess.
			{ "VolumetricLighting", false },
			// Runs once per engine copy of kMAIN into its copy texture. Native mode only.
			{ "EngineCopy", true },
		} };

		namespace Table = RenderGraph::Frame::Recipes::Table;

		// CS stages from the recipe table. Each stage is one epoch that holds its steps' passes in order.
		// Earlier steps only stage values. The last step commits them and submits the stage's one ticket.
		constexpr std::uint32_t kDeclared = RenderGraph::Frame::kSegments;
		constexpr std::uint32_t kMaxSteps = static_cast<std::uint32_t>(Table::kMaxSteps);
		// Each step that reads CS's shared constants uploads them at its own point.
		static_assert(kMaxSteps <= SharedConstants::kUploadPoints, "a stage's steps need an upload point each");
		using Step = Table::Step;
		/** @brief A stage's steps, a bit each. */
		using StepMask = std::uint64_t;
		static_assert(kMaxSteps <= 64, "a stage's steps fit a StepMask");

		/** @brief A CS stage's entry of the recipe table, as FrameAnchors reads it. */
		struct DeclaredInfo
		{
			Segment segment = Segment::Count;
			const Step* steps = nullptr;
			std::uint32_t stepCount = 0;
			SegmentNames names{};
			bool opensLast = false;
			bool switchesEverySlot = false;
			std::uint32_t worldSteps = 0;
			Table::SegmentList commitBefore{};
			Table::SegmentList commitBeforeIfStaged{};
		};

		constexpr std::array<DeclaredInfo, kDeclared> DeclaredFromTable()
		{
			std::array<DeclaredInfo, kDeclared> out{};
			for (std::uint32_t d = 0; d < kDeclared; ++d) {
				const auto& stage = Table::CsStage(d);
				out[d] = { RenderGraphRuntime::StageSegment(d), stage.steps.data(), Table::StepCount(stage), stage.names, stage.opensLast, stage.switchesEverySlot,
					stage.worldSteps, stage.commitBefore, stage.commitBeforeIfStaged };
			}
			return out;
		}
		inline constexpr std::array<DeclaredInfo, kDeclared> declaredInfo = DeclaredFromTable();

		/** @brief The versions a segment recording binds. Null versions mean the current ones. The serial tells sets apart in the cache. */
		struct RecordVersions
		{
			std::shared_ptr<const org::IResourceVersions> versions;
			std::uint64_t serial = 0;
		};

		/** @brief The frame description fields a segment recording is made for. Passes of clients that are off record only barriers. */
		struct SegmentHostData final : org::IHostExecutionData
		{
			std::uint32_t segment = 0;
			RenderGraph::Frame::SegmentFields fields;
			// The versions it binds, which may be pending. Null binds the current ones.
			std::shared_ptr<const org::IResourceVersions> versions;
			// The revision that named versions, 0 for none.
			std::uint64_t versionsSerial = 0;
			const void* TryGet(std::type_index a_type) const noexcept override
			{
				if (a_type == std::type_index(typeid(SegmentHostData)))
					return this;
				if (a_type == std::type_index(typeid(org::IResourceVersions)))
					return versions.get();
				return nullptr;
			}
		};

		/** @brief What a segment recording is for: one description, one frame slot and the versions it binds.
		*  Recording waits for no GPU work because the slot last ran four frames ago. */
		struct SegmentKey
		{
			std::uint32_t slot = 0;
			std::uint64_t versionsSerial = 0;  // RecordVersions::serial; 0 for the current versions
			RenderGraph::Frame::SegmentFields fields;
			friend bool operator==(const SegmentKey&, const SegmentKey&) = default;
		};

		/** @brief A segment key's cache hash: its fields only, so the same description for another slot or versions shares it. */
		struct SegmentKeyHash
		{
			std::uint64_t operator()(const SegmentKey& a_key) const { return RenderGraph::Frame::FieldsHash(a_key.fields); }
		};

		/** @brief A segment's recordings for its last kKeep descriptions per slot, so a toggling field records nothing new.
		*  A dropped one is asked for again at the next request. */
		struct SegmentRecordings
		{
			static constexpr std::size_t kKeep = 6 * RenderGraphRuntime::kGameFramesInFlight;
			using Cache = RenderGraph::Frame::EpochRecordings::Cache<SegmentKey, kKeep, RenderGraph::Frame::EpochRecordings::AfterDrop::AskAgain, SegmentKeyHash>;
			Cache cache;
			RenderGraph::Frame::SegmentFields last{};  // the last description's fields, to log why a new one differs
			bool any = false;
		};
		/** @brief One recording of a segment, for one key. Its state is read through its segment's cache. */
		using SegmentRecording = SegmentRecordings::Cache::Entry;

		/**
		* @brief Which passes a stage's build includes. A left-out pass gets no barriers and no recording.
		* Unlisted clients are present whole. Instances are never cut because the engine picks counts late.
		*/
		struct BuildKey
		{
			struct Client
			{
				std::shared_ptr<const ClientDesc> desc;
				bool present = true;
				std::array<std::uint64_t, 4> rows{}; // rows present, a bit per row
			};
			bool all = true; // every pass, before the stage's first key or with absence off
			std::vector<Client> clients;
			std::uint64_t serial = 0;   // keys are numbered as they are made
			std::uint64_t frame = 0;    // the frame whose Begin made it

			/** @brief a_hint is where the client likely is: keys list clients in the stage's order. */
			const Client* Find(const ClientDesc* a_desc, std::size_t a_hint = SIZE_MAX) const
			{
				if (a_hint < clients.size() && clients[a_hint].desc.get() == a_desc)
					return &clients[a_hint];
				for (const auto& client : clients)
					if (client.desc.get() == a_desc)
						return &client;
				return nullptr;
			}
		};

		/** @brief A stage's pass use for its next key, on a clock that only ticks in frames that run the stage. Render owner. */
		struct KeyUse
		{
			struct Client
			{
				std::shared_ptr<const ClientDesc> desc;
				double used = -1e30;
				std::array<double, 256> rows;
				Client() { rows.fill(-1e30); }
			};
			double clock = 0.0;
			std::chrono::steady_clock::time_point last{};
			std::vector<Client> clients;
			std::uint64_t requestedSerial = 0;  // the last key a build was asked for with, and the frame it was asked at
			std::uint64_t requestedFrame = 0;
			std::uint64_t switchedSerial = 0; // the last requested key whose build switched in
		};

		/** @brief D3D11 textures dropped on any thread, released later on the render thread. */
		struct RetiredTextures
		{
			std::mutex mutex;
			std::vector<winrt::com_ptr<ID3D11Texture2D>> textures;
			std::atomic<bool> any{ false };
		};

		/** @brief The D3D11 textures waiting for the render thread. Never destroyed. */
		RetiredTextures& Retired();

		/**
		* @brief An image's graph slot. An id import lives while an id names it. A new texture of the same shape is its next version.
		* A loose slot, from ShareImage before any id import, lives while its holders hold it. Each version owns this entry.
		*/
		struct EngineImport
		{
			winrt::com_ptr<ID3D11Texture2D> texture;  // the current version's D3D11 texture
			std::shared_ptr<org::VersionedTexture> slot;     // an id import's
			std::weak_ptr<org::VersionedTexture> looseSlot;  // a loose one's
			std::string id;                                  // the id (or the loose holder's name) it was made under, for the logs
			std::uint64_t image = 0;                         // the current version's VkImage (ID3D12Resource on D3D12)
			DxvkOrgInteropImageInfo info{}; // to import it again with more views
			org::TextureDescription views; // the current version's views, compared with a new importer's
			// The current version's graph resource, whose ImageRegistry entry carries the slot, so FindImage finds this import by image.
			std::weak_ptr<org::Resource> backing;
			bool ownsBacking = false;  // the anchors imported it (retired when they let go), else another owner's (native's), which only loses the slot

			std::shared_ptr<org::VersionedTexture> Slot() const { return slot ? slot : looseSlot.lock(); }

			EngineImport() = default;
			EngineImport(const EngineImport&) = default;
			EngineImport& operator=(const EngineImport&) = default;

			/** @brief Sends the D3D11 texture to the render thread, since the last owner may drop it on any thread. */
			~EngineImport()
			{
				if (!texture)
					return;
				auto& retired = Retired();
				const std::lock_guard lock(retired.mutex);
				retired.textures.push_back(std::move(texture));
				retired.any.store(true, std::memory_order_release);
			}
		};

		/** @brief One pass of the build. The client keeps the desc alive. */
		struct ScheduledPass
		{
			std::shared_ptr<const ClientDesc> client;
			const PassDesc* pass = nullptr;
		};

		/** @brief What every graph build makes the anchors' passes and resources from. Immutable once published. */
		struct Snapshot
		{
			std::uint64_t serial = 0;                                // State::serial when it was published
			std::vector<std::shared_ptr<const ClientDesc>> clients; // registration order
			std::vector<ScheduledPass> passes;                       // by anchor, then order key, then registration
			std::vector<std::pair<std::string, std::shared_ptr<org::VersionedTexture>>> imports;  // each id's slot
			// Each declared segment's clients in registration order, made once at Publish.
			std::array<std::vector<std::shared_ptr<const ClientDesc>>, kDeclared> segmentClients;
			// For each segmentClients entry, the segment's steps that hold it (a bit per step). Made at Publish.
			std::array<std::vector<StepMask>, kDeclared> segmentClientSteps;
			// Each declared segment's steps whose clients read CS's shared constants (a bit per step). Made at Publish.
			std::array<StepMask, kDeclared> sharedConstantSteps{};
			// Positions by id (ids are unique among the clients): in clients, and in each segmentClients. Made at Publish; the keys
			// are the descs' ids, which the snapshot holds.
			std::unordered_map<std::string_view, std::uint32_t> clientById;
			std::array<std::unordered_map<std::string_view, std::uint32_t>, kDeclared> segmentById;

			/** @brief The client with a_desc's id, or null. */
			const std::shared_ptr<const ClientDesc>* ClientOf(const ClientDesc& a_desc) const
			{
				const auto found = clientById.find(a_desc.id);
				return found != clientById.end() ? &clients[found->second] : nullptr;
			}

			/** @brief Whether it holds exactly a_desc. */
			bool HoldsDesc(const std::shared_ptr<const ClientDesc>& a_desc) const
			{
				const auto* held = a_desc ? ClientOf(*a_desc) : nullptr;
				return held && *held == a_desc;
			}
		};

		/** @brief A registered client and what the anchors keep about it. Render thread. */
		struct Client
		{
			std::shared_ptr<const ClientDesc> desc;
			// The first snapshot holding its passes and resources as they are now. Graphs built from it or later run them.
			std::uint64_t serial = 0;
			// The declared segments that hold it, a bit each. Taps check this instead of comparing client ids.
			const ClientDesc* heldOf = nullptr;
			std::uint64_t held = 0;
			// Made at Publish from desc: the anchors it has passes at (AnchorMask), and each declared segment's steps that hold it.
			std::uint32_t anchors = 0;
			std::array<StepMask, kDeclared> steps{};
			// The id's graph frame counts for test runs (null in Release), found once here rather than at every commit.
			RenderGraph::TestSupport::GraphFrames::Counts* frames = nullptr;
		};

		/**
		* @brief Gates of a registration that left the graphs. Older graphs still hold its passes and replay them,
		* so the gates stay alive while those graphs run. Each stage's staging run is zeroed at its start, so the gates read closed.
		*/
		struct RetiredGates
		{
			std::vector<std::shared_ptr<RenderGraph::RunGate>> gates;
			std::uint32_t mask = 0;    // the anchors its passes were at
			std::uint64_t serial = 0;  // the first snapshot without them
		};

		/** @brief The anchors' state. Render thread, except the snapshot and built serials, which builds also touch. */
		struct State
		{
			bool frozen = false;  // AddToFrame ran: the stages are the frame's epochs
			org::GraphHost* host = nullptr;
			std::vector<Client> clients;
			// Each client's index in clients by id, the ids in the clients' descs. Made at Publish, which follows every change.
			std::unordered_map<std::string_view, std::size_t> clientIndex;
			// Each anchor's clients by their index in clients, in order. Made at Publish, so a run walks only its own.
			std::array<std::vector<std::uint32_t>, kAnchors> anchorClients;
			std::map<std::string, std::shared_ptr<EngineImport>, std::less<>> imports; // by graph id. Ids of one image share an entry
			std::vector<std::weak_ptr<EngineImport>> loose;                             // the owners of ShareImage's slots no id names
			std::uint64_t serial = 0;                                  // bumped by every Publish
			std::function<void()> lateHook;
			std::vector<RetiredGates> retired;
			std::atomic<std::shared_ptr<const Snapshot>> snapshot;
			// The snapshot each anchor's passes were last built from: the stage's for a whole anchor, the oldest of its stages' for a shared one.
			std::array<std::atomic<std::uint64_t>, kAnchors> built{};
			// The stages with an epoch in the frame: all of them once AddToFrame ran.
			std::array<bool, kDeclared> declaredEpochs{};
			std::array<std::atomic<std::shared_ptr<const Snapshot>>, kDeclared> declaredSnapshots{};
			std::array<SegmentRecordings, kDeclared> declaredRecordings;
			// Each segment graph's passes recorded ahead, from its last attached build: their revisions go into its description.
			std::array<std::atomic<std::shared_ptr<std::vector<std::weak_ptr<org::RenderPass>>>>, kDeclared> declaredPasses{};
			// A stage's staged build and its passes recorded ahead. BeginFrame records it for every slot and switches it in whole.
			std::array<std::atomic<std::shared_ptr<const Snapshot>>, kDeclared> stagedSnapshots{};
			std::array<std::atomic<std::shared_ptr<std::vector<std::weak_ptr<org::RenderPass>>>>, kDeclared> stagedPasses{};
			// Absent-pass keys per stage. A null key means every pass. Builds read nextKeys when they start. The rest is render owner.
			std::array<std::atomic<std::shared_ptr<const BuildKey>>, kDeclared> nextKeys{};
			std::array<std::atomic<std::shared_ptr<const BuildKey>>, kDeclared> declaredKeys{};
			std::array<std::atomic<std::shared_ptr<const BuildKey>>, kDeclared> stagedKeys{};
			std::array<KeyUse, kDeclared> keyUse;
			std::uint64_t keySerial = 0;
			bool describingKey = false; // BeginFrame is describing a stage's key
			// While a client's rows are described for a frame: the build's key the frame is described against, and the client (KeyHasRow).
			const BuildKey* describingAgainst = nullptr;
			const ClientDesc* describingClient = nullptr;
			RenderGraph::Frame::Kind keyKind = RenderGraph::Frame::Kind::Count;  // the last frame's kind, for the key's kind switch
			// Each stage's frame inputs, staged by its taps until the commit. stagedFrame is 0 when nothing is staged. Render owner.
			std::array<std::uint64_t, kDeclared> stagedFrame{};
			std::array<org::RunRef, kDeclared> stagingRun{};
			// The render owner holds the staging run's latch write window (org::LatchBlock::OpenWrites) from OpenInputs to the commit.
			std::array<bool, kDeclared> stagingWindow{};
			// What runs once the stage's run is submitted: the committed clients, for their executed callbacks, and AfterSubmit's.
			std::array<std::vector<std::pair<std::shared_ptr<const ClientDesc>, Point>>, kDeclared> stagedExecuted{};
			std::array<std::vector<std::function<void()>>, kDeclared> stagedDone{};
			// What each stage's commits hold for the run (HoldForRun). Submitted with it as its resource owner. Null without any.
			std::array<std::shared_ptr<std::vector<std::shared_ptr<const void>>>, kDeclared> stagedOwners{};
			std::uint32_t commitStage = kDeclared;  // the stage whose commits are running now, or kDeclared
			// Per segment and frame slot, the description, recording and snapshot the slot's frames run on.
			// A frame takes its slot's schedule at Begin and keeps it to the end. Render owner.
			struct Scheduled
			{
				RenderGraph::Frame::SegmentFields fields;
				std::shared_ptr<const org::EpochRecording> recording;
				std::shared_ptr<const Snapshot> built;
			};
			std::array<std::array<Scheduled, RenderGraphRuntime::kGameFramesInFlight>, kDeclared> schedule{};
			// This frame's schedule. Null when the segment is absent. Render owner.
			std::array<std::shared_ptr<const org::EpochRecording>, kDeclared> frameRecording{};
			std::array<std::shared_ptr<const Snapshot>, kDeclared> frameBuilt{};
			std::array<RenderGraph::Frame::SegmentFields, kDeclared> frameWanted{};
			// The description a slot last began to wait for, per segment, and the frame it did: a switch's lag counts from it.
			std::array<std::uint64_t, kDeclared> waitHash{};
			std::array<std::uint64_t, kDeclared> waitFrame{};
			std::array<std::uint64_t, kDeclared> endedFrame{};
			// The frame whose world steps (DeclaredInfo::worldSteps) ended at EndWorldSteps. Render owner.
			std::array<std::uint64_t, kDeclared> worldEndedFrame{};
			// Taps so far of each step in the held run. Reset when the frame's first tap takes the ticket.
			std::array<std::array<std::uint32_t, kMaxSteps>, kDeclared> stepTaps{};
			std::uint32_t tapInstance = 0;  // the instance the commits running now write (TapInstance)
			std::atomic<bool> stagesOpen{ false }; // a stage holds uncommitted values. Lets BeforeGpuWork check without the mutex
			std::atomic<std::uint32_t> stagesOpenMask{ 0 }; // a bit per declared segment, for the residue census
			// A stage commit is submitting its block. The census does not count that submission.
			std::atomic<bool> submittingStage{ false };
			// GPU work submitted between a stage's first tap and its commit, by reason. It runs ahead of the stage's work on the GPU.
			std::vector<std::pair<const char*, std::uint64_t>> insideHeld;
			std::uint64_t insideHeldLines = 0;
			// The epoch whose run was already counted. Its submission calls BeforeGpuWork again, which then counts nothing. UINT32_MAX for none.
			std::uint32_t insideHeldCounted = UINT32_MAX;
		};

		using RenderGraph::Frame::SegmentFields;
		using RenderGraph::Frame::SegmentId;
		namespace Driver = RenderGraph::Frame::Driver;

		// Defined in FrameAnchors.cpp.
		std::uint32_t IndexOf(Anchor a_anchor);
		const std::array<StepMask, kDeclared>& NamedSteps(std::string_view a_id);
		std::uint32_t StepAnchorsOf(std::uint32_t a_declared);
		std::uint32_t WholeAnchorsOf(std::uint32_t a_declared);
		std::uint32_t StepAt(std::uint32_t a_declared, Anchor a_anchor);
		bool StepHolds(const Step& a_step, const ClientDesc& a_client);
		std::pair<std::uint32_t, std::uint32_t> StepInstances(const Step& a_step, const ClientDesc& a_client);
		bool SameClient(const std::shared_ptr<const ClientDesc>& a_built, const std::shared_ptr<const ClientDesc>& a_desc);
		bool PointEnded(std::uint32_t a_declared);
		std::uint32_t EpochOfDeclared(std::uint32_t a_declared);
		std::array<std::uint64_t, 4> RowsOf(const ClientDesc& a_client);
		std::pair<bool, std::array<std::uint64_t, 4>> KeyPart(const BuildKey* a_key, const ClientDesc& a_client, std::size_t a_hint = SIZE_MAX);
		std::string DiffKeys(const BuildKey* a_before, const BuildKey* a_after, const std::vector<std::shared_ptr<const ClientDesc>>& a_clients);
		bool KeyCovers(const BuildKey* a_outer, const BuildKey* a_inner, const std::vector<std::shared_ptr<const ClientDesc>>& a_clients);
		bool KeyProvisional(const BuildKey* a_key, const std::vector<std::shared_ptr<const ClientDesc>>& a_clients);
		void ServiceRetiredTextures();
		State& Anchors();
		std::unique_lock<std::recursive_mutex> Guard();
		Client* FindClient(State& a_state, std::string_view a_id);
		std::uint32_t DeclaredOfEpoch(std::uint32_t a_epoch);
		std::uint32_t DeclaredOfAnchor(const State& a_state, std::uint32_t a_index);
		void Publish(State& a_state);
		void Rebuild(State& a_state, std::uint32_t a_anchorMask, std::string_view a_reason, bool a_structural = false);
		void PruneRetired(State& a_state);
		bool WaitsToJoin(const State& a_state, const Client& a_client);
		std::string IdsOf(const std::vector<std::shared_ptr<const ClientDesc>>& a_clients);
		const std::vector<std::shared_ptr<const ClientDesc>>& SegmentClients(const Snapshot& a_snapshot, std::uint32_t a_declared);
		bool ClientHolds(Client& a_client, std::uint32_t a_declared);
		bool StepUsesSharedConstants(const Snapshot& a_snapshot, std::uint32_t a_declared, std::uint32_t a_step);
		bool SegmentUsesSharedConstants(const Snapshot& a_snapshot, std::uint32_t a_declared);

		// Defined in FrameAnchorsStages.cpp.
		SegmentFields DescribeDeclaredFrom(State& a_state, std::uint32_t a_declared, bool a_declaredByKind, const std::shared_ptr<const Snapshot>& a_built,
			const std::shared_ptr<std::vector<std::weak_ptr<org::RenderPass>>>& a_passes, std::uint64_t a_graph, const BuildKey* a_key, bool a_keyed);
		std::shared_ptr<SegmentRecording> RequestDeclared(State& a_state, std::uint32_t a_declared, const SegmentFields& a_fields, std::uint32_t a_slot,
			std::uint64_t a_frame, std::string_view a_why, bool* a_asked = nullptr, const RecordVersions& a_versions = {});
		void DropStaged(State& a_state, std::uint32_t a_declared);
		bool WindowOpen(const State& a_state, std::uint32_t a_declared);
		bool StepTakesTaps(const State& a_state, std::uint32_t a_declared, std::uint32_t a_step);
		StepMask ClosedSteps(const State& a_state, std::uint32_t a_declared);
		bool WorldStepsEnded(const State& a_state, std::uint32_t a_declared);
	}
}
