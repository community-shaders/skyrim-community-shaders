#pragma once

// What the FrameAnchors*.cpp files share. Only they include it.

#include "RenderGraph/BuildKey.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "RenderGraph/Native/NativeInterop.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/SharedConstants.h"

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

		inline constexpr std::array<const char*, kAnchors> kAnchorNames{
			"ReflectionsPrepass",
			"SkyReflections",
			"EarlyPrepass",
			"DepthDone",
			"Prepass",
			"Sky",
			"DeferredPasses",
			"DeferredComposite",
			"PostComposite",
			"Upscale",
			"Tonemap",
			"FrameGeneration",
			"Present",
			"Overlay",
			"HDROutput",
			"EngineShadowClear",
			"EngineFrameClear",
			"EngineDepthCopy",
			"Interface",
			"ImageSpace",
			"EngineDraws",
			"EngineQueries",
			"VolumetricLighting",
			"EngineCopy",
		};

		namespace Table = RenderGraph::Frame::Recipes::Table;

		// A CS stage is one epoch with its steps' passes in order. Its steps only stage values; the last commits them and submits.
		constexpr std::uint32_t kDeclared = RenderGraph::Frame::kSegments;
		constexpr std::uint32_t kMaxSteps = static_cast<std::uint32_t>(Table::kMaxSteps);
		using Step = Table::Step;
		using StepMask = std::uint64_t;
		/** @brief A bit per declared segment. */
		using StageMask = std::uint64_t;
		constexpr StageMask kEveryStage = ~StageMask{ 0 };
		static_assert(kDeclared <= 64, "the stages fit a StageMask");
		static_assert(kMaxSteps <= 64, "a stage's steps fit a StepMask");

		/** @brief A CS stage's entry of the recipe table. */
		struct DeclaredInfo
		{
			Segment segment = Segment::Count;
			const Step* steps = nullptr;
			std::uint32_t stepCount = 0;
			SegmentNames names{};
			bool opensLast = false;
			bool switchesEverySlot = false;
			std::uint32_t worldSteps = 0;
		};

		constexpr std::array<DeclaredInfo, kDeclared> DeclaredFromTable()
		{
			std::array<DeclaredInfo, kDeclared> out{};
			for (std::uint32_t d = 0; d < kDeclared; ++d) {
				const auto& stage = Table::CsStage(d);
				out[d] = { RenderGraphRuntime::StageSegment(d), stage.steps.data(), Table::StepCount(stage), stage.names, stage.opensLast, stage.switchesEverySlot,
					Table::WorldSteps(stage) };
			}
			return out;
		}
		inline constexpr std::array<DeclaredInfo, kDeclared> declaredInfo = DeclaredFromTable();

		/** @brief The versions a segment recording binds. Null means the current ones. The serial tells sets apart in the cache. */
		struct RecordVersions
		{
			std::shared_ptr<const org::IResourceVersions> versions;
			std::uint64_t serial = 0;
		};

		/** @brief What a segment recording is made for. Passes of clients that are off record only barriers. */
		struct SegmentHostData final : org::IHostExecutionData
		{
			std::uint32_t segment = 0;
			RenderGraph::Frame::SegmentFields fields;
			// Null binds the current ones.
			std::shared_ptr<const org::IResourceVersions> versions;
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

		/** @brief What a segment recording is for. Recording waits for no GPU work, since the slot last ran four frames ago. */
		struct SegmentKey
		{
			std::uint32_t slot = 0;
			std::uint64_t versionsSerial = 0;  // 0 for the current versions
			RenderGraph::Frame::SegmentFields fields;
			friend bool operator==(const SegmentKey&, const SegmentKey&) = default;
		};

		/** @brief The fields only, so that the same description for another slot or versions shares the hash. */
		struct SegmentKeyHash
		{
			std::uint64_t operator()(const SegmentKey& a_key) const { return RenderGraph::Frame::FieldsHash(a_key.fields); }
		};

		/** @brief A segment's recordings for its last kKeep descriptions per slot, so a toggling field records nothing new. */
		struct SegmentRecordings
		{
			static constexpr std::size_t kKeep = 6 * RenderGraphRuntime::kGameFramesInFlight;
			using Cache = RenderGraph::Frame::EpochRecordings::Cache<SegmentKey, kKeep, RenderGraph::Frame::EpochRecordings::AfterDrop::AskAgain, SegmentKeyHash>;
			Cache cache;
			RenderGraph::Frame::SegmentFields last{};  // to log why a new description differs
			bool any = false;
		};
		using SegmentRecording = SegmentRecordings::Cache::Entry;

		using BuildKey = BuildKeyOf<ClientDesc>;

		/** @brief When a stage's passes were last used, for its next key, on a clock that only runs in frames with the stage. */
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
			std::uint64_t requestedSerial = 0;  // the last key asked for, and the frame of the request
			std::uint64_t requestedFrame = 0;
			std::uint64_t switchedSerial = 0;  // the last requested key whose build switched in
		};

		/** @brief An image's graph slot. It lives while an id names it, or for a loose slot (ShareImage) while its holders hold it. */
		struct EngineImport
		{
			winrt::com_ptr<ID3D11Texture2D> texture;  // the current version's
			std::shared_ptr<org::VersionedTexture> slot;
			std::weak_ptr<org::VersionedTexture> looseSlot;
			std::string id;                 // the id or the loose holder's name, for the logs
			std::uint64_t image = 0;        // the current version's VkImage or ID3D12Resource
			NativeImageInfo info{};         // to import it again with more views
			org::TextureDescription views;  // the current version's
			// The current version's. Its ImageRegistry entry carries the slot, so FindImage finds this import by image.
			std::weak_ptr<org::Resource> backing;
			bool ownsBacking = false;  // the anchors imported it, and not native, for example

			std::shared_ptr<org::VersionedTexture> Slot() const { return slot ? slot : looseSlot.lock(); }
		};

		/** @brief The client keeps the desc alive. */
		struct ScheduledPass
		{
			std::shared_ptr<const ClientDesc> client;
			const PassDesc* pass = nullptr;
		};

		/** @brief What every graph build makes the anchors' passes and resources from. Immutable once published. */
		struct Snapshot
		{
			std::uint64_t serial = 0;                                                             // State::serial then
			std::vector<std::shared_ptr<const ClientDesc>> clients;                               // in registration order
			std::vector<ScheduledPass> passes;                                                    // by anchor, then order key, then registration
			std::vector<std::pair<std::string, std::shared_ptr<org::VersionedTexture>>> imports;  // each id's slot
			// Each declared segment's clients in registration order, and the steps that hold each.
			std::array<std::vector<std::shared_ptr<const ClientDesc>>, kDeclared> segmentClients;
			std::array<std::vector<StepMask>, kDeclared> segmentClientSteps;
			// Each declared segment's steps whose clients read CS's shared constants.
			std::array<StepMask, kDeclared> sharedConstantSteps{};
			// Positions in clients and in each segmentClients. The keys are the descs' ids.
			std::unordered_map<std::string_view, std::uint32_t> clientById;
			std::array<std::unordered_map<std::string_view, std::uint32_t>, kDeclared> segmentById;

			const std::shared_ptr<const ClientDesc>* ClientOf(const ClientDesc& a_desc) const
			{
				const auto found = clientById.find(a_desc.id);
				return found != clientById.end() ? &clients[found->second] : nullptr;
			}

			bool HoldsDesc(const std::shared_ptr<const ClientDesc>& a_desc) const
			{
				const auto* held = a_desc ? ClientOf(*a_desc) : nullptr;
				return held && *held == a_desc;
			}
		};

		/** @brief One build of a stage's graph. The build fills it, and it does not change once the build is staged or attached. */
		struct StageBuilt
		{
			std::shared_ptr<const Snapshot> snapshot;
			std::shared_ptr<const BuildKey> key;  // null: every pass
			// Recorded ahead, so their revisions go into the stage's description.
			std::vector<std::weak_ptr<org::RenderPass>> passes;
		};

		/** @brief Render thread. */
		struct Client
		{
			std::shared_ptr<const ClientDesc> desc;
			// The first snapshot holding it as it is now.
			std::uint64_t serial = 0;
			// The declared segments that hold it (HeldStages caches them for heldOf), so taps need not compare ids.
			const ClientDesc* heldOf = nullptr;
			StageMask held = 0;
			// Made by IndexClients: the anchors it has passes at, and each declared segment's steps that hold it.
			std::uint32_t anchors = 0;
			std::array<StepMask, kDeclared> steps{};
			// Not in the next builds (Retire). It goes once no attached build holds it.
			bool retired = false;
		};

		/** @brief Render thread, except the snapshot and built serials, which builds also touch. */
		struct State
		{
			org::GraphHost* host = nullptr;
			std::vector<Client> clients;
			// Made with each change of clients: indices in it, by id and by anchor.
			std::unordered_map<std::string_view, std::size_t> clientIndex;
			std::array<std::vector<std::uint32_t>, kAnchors> anchorClients;
			std::map<std::string, std::shared_ptr<EngineImport>, std::less<>> imports;  // by graph id. Ids of one image share an entry
			std::vector<std::weak_ptr<EngineImport>> loose;                             // ShareImage's slots that no id names
			std::uint64_t serial = 0;                                                   // of the last Publish
			// These atomics have two readers, the build lane and the render owner, so they can't be a LatestSlot. They change with a build or
			// a revision, not with a frame, so the short lock in MSVC's atomic shared_ptr does not matter.
			std::atomic<std::shared_ptr<const Snapshot>> snapshot;
			std::array<SegmentRecordings, kDeclared> declaredRecordings;
			// Each stage's attached build, and its staged one, which a frame revision records for every slot and switches in whole.
			std::array<std::atomic<std::shared_ptr<const StageBuilt>>, kDeclared> attachedBuilds{};
			std::array<std::atomic<std::shared_ptr<const StageBuilt>>, kDeclared> stagedBuilds{};
			// The absent-pass key of each stage's next build, which reads it when it starts. Null means every pass.
			std::array<std::atomic<std::shared_ptr<const BuildKey>>, kDeclared> nextKeys{};
			std::array<KeyUse, kDeclared> keyUse;
			std::uint64_t keySerial = 0;
			bool describingKey = false;  // BeginFrame is describing a stage's key
			// While a client's rows are described: the build's key they are described against, the client, and the frame slots' parity.
			const BuildKey* describingAgainst = nullptr;
			const ClientDesc* describingClient = nullptr;
			std::uint32_t describingParity = 0;
			// Each stage's frame inputs, staged by its taps until the commit. stagedFrame is 0 when nothing is staged.
			std::array<std::uint64_t, kDeclared> stagedFrame{};
			std::array<org::RunRef, kDeclared> stagingRun{};
			// Holds the run's latch write window (org::LatchBlock::OpenWrites) from OpenInputs to the commit.
			std::array<bool, kDeclared> stagingWindow{};
			// What runs once the stage's run is submitted: the executed callbacks of its clients, and AfterSubmit's.
			std::array<std::vector<std::pair<std::shared_ptr<const ClientDesc>, Point>>, kDeclared> stagedExecuted{};
			std::array<std::vector<std::function<void()>>, kDeclared> stagedDone{};
			// What the commits hold for the run (HoldForRun), submitted as its resource owner. Null without any.
			std::array<std::shared_ptr<std::vector<std::shared_ptr<const void>>>, kDeclared> stagedOwners{};
			std::uint32_t commitStage = kDeclared;  // whose commits are running now, or kDeclared
			// What each frame slot runs on, per segment. A frame takes its slot's schedule at Begin and keeps it to the end.
			struct Scheduled
			{
				RenderGraph::Frame::SegmentFields fields;
				std::shared_ptr<const org::EpochRecording> recording;
				std::shared_ptr<const Snapshot> built;
			};
			std::array<std::array<Scheduled, RenderGraphRuntime::kGameFramesInFlight>, kDeclared> schedule{};
			// This frame's schedule. Null when the segment is absent.
			std::array<std::shared_ptr<const org::EpochRecording>, kDeclared> frameRecording{};
			std::array<std::shared_ptr<const Snapshot>, kDeclared> frameBuilt{};
			std::array<RenderGraph::Frame::SegmentFields, kDeclared> frameWanted{};
			// The description a slot last began to wait for, and when, for a switch's lag.
			std::array<std::uint64_t, kDeclared> waitHash{};
			std::array<std::uint64_t, kDeclared> waitFrame{};
			std::array<std::uint64_t, kDeclared> endedFrame{};
			// The frame whose world steps ended at EndWorldSteps.
			std::array<std::uint64_t, kDeclared> worldEndedFrame{};
			// Taps so far of each step in the held run.
			std::array<std::array<std::uint32_t, kMaxSteps>, kDeclared> stepTaps{};
			std::uint32_t tapInstance = 0;          // the instance the commits running now write
			std::atomic<bool> stagesOpen{ false };  // a stage holds uncommitted values. Lets BeforeGpuWork check without the mutex
			// A stage commit is submitting its own block.
			std::atomic<bool> submittingStage{ false };
			std::uint64_t insideHeldLines = 0;  // BeforeGpuWork's warnings so far
		};

		using RenderGraph::Frame::SegmentFields;
		using RenderGraph::Frame::SegmentId;
		namespace Driver = RenderGraph::Frame::Driver;

		// Defined in FrameAnchors.cpp.
		std::uint32_t IndexOf(Anchor a_anchor);
		const std::array<StepMask, kDeclared>& NamedSteps(std::string_view a_id);
		std::uint32_t StepAt(std::uint32_t a_declared, Anchor a_anchor);
		bool StepHolds(const Step& a_step, const ClientDesc& a_client);
		StageMask StagesHolding(const ClientDesc& a_client);
		std::pair<std::uint32_t, std::uint32_t> StepInstances(const Step& a_step, const ClientDesc& a_client);
		bool SameClient(const std::shared_ptr<const ClientDesc>& a_built, const std::shared_ptr<const ClientDesc>& a_desc);
		std::uint32_t EpochOfDeclared(std::uint32_t a_declared);
		std::string DiffKeys(const BuildKey* a_before, const BuildKey* a_after, const std::vector<std::shared_ptr<const ClientDesc>>& a_clients);
		State& Anchors();
		std::unique_lock<std::recursive_mutex> Guard();
		Client* FindClient(State& a_state, std::string_view a_id);
		std::uint32_t DeclaredOfEpoch(std::uint32_t a_epoch);
		std::uint32_t DeclaredOfAnchor(std::uint32_t a_index);
		void Publish(State& a_state);
		void DropRetired(State& a_state);
		void Rebuild(State& a_state, StageMask a_stages, std::string_view a_reason, bool a_structural = false);
		StageMask HeldStages(Client& a_client);
		bool WaitsToJoin(const State& a_state, Client& a_client);
		std::string IdsOf(const std::vector<std::shared_ptr<const ClientDesc>>& a_clients);
		const std::vector<std::shared_ptr<const ClientDesc>>& SegmentClients(const Snapshot& a_snapshot, std::uint32_t a_declared);
		bool ClientHolds(Client& a_client, std::uint32_t a_declared);
		bool StepUsesSharedConstants(const Snapshot& a_snapshot, std::uint32_t a_declared, std::uint32_t a_step);

		// Defined in FrameAnchorsStages.cpp.
		SegmentFields DescribeDeclaredFrom(State& a_state, std::uint32_t a_declared, bool a_declaredByKind, const StageBuilt* a_built, std::uint64_t a_graph,
			bool a_keyed, std::uint32_t a_parity);
		std::shared_ptr<SegmentRecording> RequestDeclared(State& a_state, std::uint32_t a_declared, const SegmentFields& a_fields, std::uint32_t a_slot,
			std::uint64_t a_frame, std::string_view a_why, bool* a_asked = nullptr, const RecordVersions& a_versions = {});
		void DropStaged(State& a_state, std::uint32_t a_declared);
		bool WindowOpen(const State& a_state, std::uint32_t a_declared);
		bool StepTakesTaps(const State& a_state, std::uint32_t a_declared, std::uint32_t a_step);
		StepMask ClosedSteps(const State& a_state, std::uint32_t a_declared);
		bool WorldStepsEnded(const State& a_state, std::uint32_t a_declared);
	}
}
