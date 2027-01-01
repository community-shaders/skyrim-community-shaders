#pragma once

// The state of IndirectDraws' threads and the functions over it. Groups of it live in the Impl/ headers as bases. Shadow and occlusion
// view state belongs to ShadowEngine, which reaches Impl only through ShadowHost.

namespace SceneRenderer
{
	using namespace Draws;
}

// Later headers use names from earlier ones, so the order is kept by hand.
// clang-format off
#include <ORGModuleServices/Async/PublishedValue.h>

#include "SceneRenderer/Api/LightVolumes.h"
#include "SceneRenderer/Render/Epochs/ExecutionOwners.h"
#include "SceneRenderer/Render/Impl/Producer.h"
#include "SceneRenderer/Render/Impl/SnapshotBuilder.h"
#include "SceneRenderer/Render/Impl/Stats.h"
#include "SceneRenderer/Render/Impl/Views.h"
#include "SceneRenderer/Render/Revision/Participant.h"
#include "SceneRenderer/Render/Shadow/ShadowEngine.h"

#include <atomic>
#include <Render/RunRef.h>
// clang-format on

namespace SceneRenderer
{
	namespace Draws
	{
		struct MainCommit;
	}

	/** @brief The adopted revision's family pipelines, for the game half's family decisions. Immutable once published. */
	struct FamilyRenderState
	{
		std::array<std::shared_ptr<const FamilyPipelines>, Extensions::kDrawFamilies> adopted;
	};

	struct IndirectDraws::Impl final : ImplSnapshotBuilder, ImplViews, ImplProducer, ImplStats, ShadowHost
	{
		std::shared_ptr<Resources> resources;
		// A change of formats rebuilds the resources and the graph.
		TargetFormats formats{};
		std::uint32_t width = 0, height = 0;
		std::optional<Draws::Capture> pending;

		/** @brief The main resources' parts sized by the display, made on the build executor. The render thread reads made only once done is set. */
		struct Sizing
		{
			std::uint32_t width = 0, height = 0;
			std::shared_ptr<Resources> made;  // the sized parts and the dispatch signatures, nothing else yet
			bool failed = false;
			std::atomic<bool> done{ false };
		};
		// Render thread. The job for the newest display size the builds don't have yet, or null.
		std::shared_ptr<Sizing> sizing;
		// Render thread. The main resources for a new display size, which the builds and the snapshot builder already use. They become
		// resources when the frame adopts the first scene made for them.
		std::shared_ptr<Resources> pendingResources;
		/** @brief Render thread. The main resources the builds and the snapshot builder are for. */
		const std::shared_ptr<Resources>& AheadMain() const { return pendingResources ? pendingResources : resources; }
		/**
		 * @brief Render thread, in the adoption point. Starts the sized parts for a new DisplaySize, and hands the new main resources to
		 * the builds once they are made and no others wait for their scene.
		 */
		void FollowDisplaySize();
		void AdoptPendingMain();

		std::unique_ptr<ShadowEngine> shadowEngine = std::make_unique<ShadowEngine>(*this);
		/** @brief Grows the main layout and its resources to the draw bound. A bound over the device's max sequence count is a hard failure. */
		void RequireMain(GrowthBuild& a_build, Resources& a_resources, RevisionMake& a_make);
		/** @brief Plans the colour segment's plain buckets and makes room for them in the decal sub-ranges, count words and latch. */
		void RequireMainClasses(GrowthBuild& a_build, Resources& a_resources, RevisionMake& a_make);
		/** @brief Makes room in the index pool for every geometry, relaying out a fragmented pool. */
		void RequireIndexPool(GrowthBuild& a_build, SceneBuffers& a_scene, const SceneTables& a_tables, std::uint32_t a_generation);
		void ReserveMainLatch(std::uint32_t a_cascades, std::uint32_t a_shadowVolumes, std::uint32_t a_buckets = 0, std::uint32_t a_plainMapWords = 0);
		/** @brief Lays out every latch block. Call once per make, after every reserve. */
		void RequireLatches(GrowthBuild& a_build);

		std::vector<std::shared_ptr<org::runtime::StagedUploadBatch>> commitStagedPool;
		ResidentRegion mainRegion;
		void PostFit();
		/** @brief Render thread. Brings aheadInputs up to date in place, so a frame that changes nothing allocates nothing. */
		void UpdateAheadInputs();
		/** @brief Render thread. Why no epoch can draw the adopted scene, or null when it can be drawn. */
		const char* SceneRefusal() const;
		/** @brief Render thread, at a scene's install. Warns once per recording that binds a version the frame does not read. */
		void CheckSceneVersions(const SceneSnapshot& a_snapshot);

		/** @brief The snapshot builder's pump. Never destroyed. */
		org::async::SerializedTaskPump& SnapshotPump();
		void SnapshotPass();
		// True when the view batches for the payload are made or not wanted.
		bool ViewBatchesReady();
		// True when the payload is made, failed or not wanted, so a snapshot can be posted.
		bool PayloadSettled();
		/** @brief Builder. What draws built now would be built from. */
		DrawPublication::Source DrawsSource(const NamedVersions* a_sealed) const;
		/** @brief Builder. Builds the work item's draws from the producer's inputs and embeds the buffer addresses of the sealed versions. */
		void BuildSnapshotDraws(const NamedVersions* a_sealed, const MainLayout* a_layout);
		/**
		 * @brief Builder. Makes and posts the payload for its draws once every part is GPU ready, one source at a time. It is published only
		 * for a snapshot the frame will adopt, so it can wait for the frame's take.
		 */
		void PublishPayload();
		/** @brief Builder. True when its draws have something to draw and so need a payload. */
		bool PayloadWanted() const;
		/** @brief Builder. Posts the snapshot of its work item with the completed revision. */
		void PostSnapshot(std::shared_ptr<const SceneRevision> a_revision);
		// The report functions reset their counters.
		/** @brief Builder. Makes a publication's stream views and payloads, in publication order. */
		std::shared_ptr<const DrawPublication> RunAhead(std::shared_ptr<const SceneTables> a_tables, const NamedVersions* a_sealed, const MainLayout* a_layout,
			const Lookups& a_lookups, std::uint32_t a_generation, std::uint32_t a_frame);
		/** @brief Depth commit. Hands the last visibility events to the decode task. */
		void ArmVisibilityReadback(SceneBuffers& a_scene, CommitUploads& a_uploads);
		std::uint32_t InstalledPipelineSlots() const
		{
			const auto* draws = InstalledDraws();
			return draws && draws->tables ? static_cast<std::uint32_t>(draws->tables->pipelines.size()) : 0u;
		}
		// Builds ahead run one at a time in publication order, so they can share these buffers.
		std::shared_ptr<SceneBuffers> scene;
		/** @brief What the last decision found of a draw family. */
		enum FamilyStateBit : std::uint8_t
		{
			kFamilyOwned = 1u << 0,     // DCLF draws it
			kFamilyWaiting = 1u << 1,   // not drawn: it waited for its pipelines
			kFamilyEmpty = 1u << 2,     // has nothing to draw. A view that shows its root is complete without it
			kFamilyExpected = 1u << 3,  // an exterior asked for its pipelines, with something to draw or not
			kFamilyBuilding = 1u << 4,  // expected, and its pipelines are still to come
			kFamilyFailed = 1u << 5,    // expected, but its pipelines cannot be built
		};
		// By draw family. The game half writes a family's bits in one store, so readers see one decision and not parts of two.
		std::array<std::atomic<std::uint8_t>, Extensions::kDrawFamilies> familyState{};
		/** @brief Any thread. */
		std::uint8_t FamilyState(std::size_t a_family) const { return familyState[a_family].load(std::memory_order_acquire); }
		// The render side's last published state, and the game half's copy for one decision.
		org::async::PublishedValue<const FamilyRenderState> familyRenderState;
		std::shared_ptr<const FamilyRenderState> familyInputs;
		/** @brief Render thread. Creates a view's graph resources once its targets are known. */
		bool SetupView(ViewKind a_kind);
		void RequireView(GrowthBuild& a_build, ViewResources& a_view, std::uint32_t a_slots, std::uint32_t a_buckets, std::uint32_t a_draws);
		/** @brief Imports a DepthTarget view's target, kPOST_ZPREPASS_COPY, again whenever it changes. */
		bool ImportViewDepthTarget(ViewKind a_kind);
		/** @brief Imports a ColourWithOwnDepth view's engine target with DCLF's own depth, again whenever it changes. */
		bool ImportViewColourTarget(ViewKind a_kind, ID3D11Texture2D* a_texture);
		/** @brief An Owned view's colour array and depth, made once its target formats are set. */
		bool ImportViewOwnedTarget(ViewKind a_kind);
		/** @brief A trees view's family rows for a commit, empty for a family that is not DCLF's. */
		ViewFamilyRows ViewFaceRows(ViewKind a_kind, const ViewFrame& a_shape, std::vector<std::shared_ptr<const void>>& a_owners);
		/** @brief Writes the frame's local shadow volumes into the latch of a view that takes them (TakesShadowVolumes). */
		void LatchViewShadowVolumes(const ViewFrame& a_shape, const org::RunRef& a_run);
		/** @brief Render thread. Writes a view's faces and family rows into the shape's latch. */
		void CommitView(const ViewFrame& a_shape, std::span<const ViewFace> a_faces, std::uint32_t a_inputs, const ViewFamilyRows* a_rows);
		// CPU mode. Posts a hosted epoch's committed view for the depth site to draw.
		void PostHostedView(ViewKind a_view, std::uint32_t a_epoch, std::span<const ViewFace> a_faces);
		IndirectDraws::ViewSubmit SubmitDirectViewEpoch(ViewKind a_view, std::uint32_t a_epoch, RenderGraphRuntime::Segment a_segment,
			std::span<const ViewFace> a_faces);
		/** @brief Commits a hosted view epoch. Returns NoRevision outside its host's commit or when uncovered. */
		IndirectDraws::ViewSubmit CommitHostedView(ViewKind a_view, std::uint32_t a_epoch, const IndirectDraws::ViewListed& a_listed, std::span<const ViewFace> a_faces);
		/** @brief Render thread. This frame's colour commit, or null when the frame has none. */
		const MainPayload* CommittedColour() const;
		/** @brief What an epoch must keep alive until it retires. False without a cleanup lane. */
		ExecutionOwners EpochOwners();
		/** @brief Render thread. Makes the tables of the scene on the first call. */
		void EnsureSceneBuffers(rhi::Device a_device);
		std::shared_ptr<SceneBuffers> ShadowSceneBuffers(rhi::Device a_device) override
		{
			EnsureSceneBuffers(a_device);
			return scene;
		}
		void ShadowResourcesMade(const std::shared_ptr<ShadowResources>& a_shadow) override
		{
			if (resources)
				resources->shadow = a_shadow;
			if (pendingResources)
				pendingResources->shadow = a_shadow;
		}
		void RequireSceneTables(GrowthBuild& a_build, SceneBuffers& a_scene, const SceneTables& a_tables);
		ObjectRecordStore objectStore;
		ExtrasStore extrasStore;
		GeometryStore geometryStore;
		// What this frame's main epochs committed. Forward and first person draw the colour one's.
		std::array<const MainPayload*, 2> committedPayload{};
		std::array<std::uint32_t, 2> committedFrame{};
		MainRows mainRows;

		/** @brief Render thread. Packs an epoch's per-frame constant blocks from CS's frame. */
		void PackFrameBlocks(bool a_depthOnly, FrameBlocks& a_out);

		AheadInputs aheadInputs;  // the render thread's, as they are now
		void CommitMainPayload(const Draws::Capture& a_capture, const FrameBlocks& a_blocks, bool a_depthOnly, const MainPayload& a_payload,
			const std::shared_ptr<Resources>& a_resources, IndirectDraws::Stats& a_stats,
			std::vector<std::shared_ptr<const void>>& a_bindingOwners, const EpochRevision& a_revision);
		void CommitShadowInputs(bool a_depthOnly, const PassFrame& a_shape, std::uint32_t a_revisionEpoch);
		void ResolveFrameTextures(const MainCommit& a_commit, std::array<std::uint32_t, kTextureRegisters>& a_frameTextures);
		void UploadSceneStreams(const MainCommit& a_commit);
		void ZeroCommitCounts(const MainCommit& a_commit);
		std::uint32_t WriteDepthBuckets(const MainCommit& a_commit, BuildDrawsLatch& a_latch);
		void WriteShadowLatch(const MainCommit& a_commit, BuildDrawsLatch& a_latch);
		void WriteClassRegion(const MainCommit& a_commit, BuildDrawsLatch& a_latch);

		// Colour commits whose sun test ran without the sun's cascades.
		DCLF::Reports::Window sunTestWindow;
		std::uint32_t sunTestEmpty = 0;

		std::vector<GpuCascade> sunCascades;
		std::vector<GpuShadowVolume> shadowVolumes;
		// Of the last view commit that takes them, clamped to its layout.
		std::vector<GpuShadowVolume> viewShadowVolumes;
		std::vector<std::uint32_t> zBucketZeros;
		std::vector<std::uint32_t> plainCountZeros;

		void ServeRevisionRequests();
		/** @brief Render thread. Serves the revision code's requests, polls the build manager, and posts moved revision inputs. */
		void BuildIfAsked();
		/** @brief Render thread. What DCLF's epoch graphs are built from. A new value only when something changed. */
		std::shared_ptr<const BuildState> CurrentBuildState();
		std::shared_ptr<const BuildState> buildState;
		/** @brief Render thread, after each build manager poll. Once no DCLF epoch waits for a build, the newest build state is the built one. */
		void SettleBuildState();
		/** @brief Render thread. Has DCLF's epoch graphs built on the scene worker. They attach with a snapshot at a Begin. */
		void RegisterGraphBuilds();
		bool graphBuildsRegistered = false;
		void UpdateConditionsAtAdoption();
		/** @brief Render thread. Gives back ready tickets of epochs not in a_submitted while recordings are outstanding. */
		void ReleaseTicketsForRecordings(org::GraphHost& a_host, std::uint64_t a_submitted);
		void PostRevisionInputs() override;
		/** @brief Builder. Makes and assembles a scene revision from the publication and the producer's inputs alone. False when it must wait for something. */
		bool MakeRevision(const ScenePublication& a_publication, std::uint32_t a_frame);
		void RequireRevisionSet(RevisionMake& a_make, GrowthBuild& a_build);
		void RequireRevisionViews(RevisionMake& a_make, GrowthBuild& a_build);
		void RequireRevisionLatched(RevisionMake& a_make, GrowthBuild& a_build);
		void MakeMainShapes(RevisionMake& a_make, const NamedVersions& a_sealed, const MainLayout& a_layout);
		void MakeViewShapes(RevisionMake& a_make, const NamedVersions& a_sealed);
		/** @brief Registers the latch handles once and lays out each latch once its resources exist. */
		void EnsureRevisionLatches();

		/** @brief Builder. Assembles the revision and asks for the recordings it lacks. False while a needed build is pending. */
		bool AssembleRevision(std::uint32_t a_frame);
		enum class Recordings : std::uint8_t
		{
			Pending,
			Ready,
			Dropped  // a graph build dropped one, so the revision must be made again
		};
		/** @brief Builder. Completes the last revision once every recording it waits for settled. */
		Recordings TakeRecordings();
		/** @brief The selected revision's shape and recordings, empty when coverage let a frame through without them. */
		EpochRevision RevisionOf(std::uint32_t a_epoch);
		/** @brief Whether this frame draws a_epoch. */
		bool EpochCovered(std::uint32_t a_epoch) const;
		void DecideEpochCoverage();
		void DecideViewCoverage(ViewKind a_kind, bool a_main, std::uint32_t a_frame);
		void SubmitRevisionRecording(std::uint32_t a_epoch, const RevisionRecordings& a_recordings, std::size_t a_index);
		std::string RevisionReport();
		/** @brief The key of the make's shapes. */
		std::uint64_t RevisionShapesKey(const NamedVersions& a_sealed, const RevisionMake& a_make) const;
		void MixMainShapesKey(const RevisionMake& a_make, ShapesKeyMixer& a_mixer) const;
		void MixViewShapesKey(ShapesKeyMixer& a_mixer) const;
		// Registered in ShapeKind order, which every loop over the participants relies on.
		struct MainParticipant final : RevisionParticipant
		{
			explicit MainParticipant(Impl& a_owner) :
				owner(a_owner)
			{}
			Impl& owner;
			void RequireSequences(RevisionMake& a_make, GrowthBuild& a_build) override { owner.RequireRevisionSet(a_make, a_build); }
			void RequireLatched(RevisionMake& a_make, GrowthBuild& a_build) override { owner.RequireRevisionLatched(a_make, a_build); }
			void MixShapesKey(const RevisionMake& a_make, ShapesKeyMixer& a_mixer) const override { owner.MixMainShapesKey(a_make, a_mixer); }
			void MakeShapes(RevisionMake& a_make, const NamedVersions& a_sealed, const MainLayout& a_layout) override { owner.MakeMainShapes(a_make, a_sealed, a_layout); }
		};
		struct ViewParticipant final : RevisionParticipant
		{
			explicit ViewParticipant(Impl& a_owner) :
				owner(a_owner)
			{}
			Impl& owner;
			void RequireSequences(RevisionMake& a_make, GrowthBuild& a_build) override { owner.RequireRevisionViews(a_make, a_build); }
			void MixShapesKey(const RevisionMake&, ShapesKeyMixer& a_mixer) const override { owner.MixViewShapesKey(a_mixer); }
			void MakeShapes(RevisionMake& a_make, const NamedVersions& a_sealed, const MainLayout&) override { owner.MakeViewShapes(a_make, a_sealed); }
		};
		MainParticipant mainParticipant{ *this };
		ViewParticipant viewParticipant{ *this };
		std::array<RevisionParticipant*, 3> participants{ &mainParticipant, shadowEngine.get(), &viewParticipant };

		std::uint32_t loggedReasons = 0;

		bool NotReady(std::uint32_t a_reason, const char* a_what)
		{
			if (!((loggedReasons >> a_reason) & 1)) {
				loggedReasons |= 1u << a_reason;
				logger::info("[DCLF] Main-pass draws not ready: {}", a_what);
			}
			return false;
		}

		bool Setup(const Draws::Capture& a_capture, bool a_depthOnly = false);
		bool CreateMainBuffers(Resources& a_state, rhi::Device a_device);
		bool ImportMainTargets(Resources& a_state, const Draws::Capture& a_capture, const D3D11_TEXTURE2D_DESC& a_target,
			const TargetFormats& a_targets);
	};
}
