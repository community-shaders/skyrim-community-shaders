#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "RenderGraph/Frame/Revision.h"
#include "SceneRenderer/Api/Views.h"
#include "SceneRenderer/Render/IndirectDrawStats.h"

struct ID3D11Texture2D;

namespace RE
{
	class NiFrustum;
	class NiTransform;
}

namespace org::services
{
	class NamedVersions;
}

namespace FrameAnchors
{
	class Texture;
}

namespace DCLF
{
	namespace Diagnostics
	{
		struct DrawsView;
	}
}

namespace SceneRenderer
{
	enum class WaitReason : std::uint8_t;
	struct Lookups;
	class FrameValueStaging;
	struct FrameValueTarget;
	struct LookupsResolveState;
	struct FamilyPipelines;
	struct FamilyRenderState;
	struct ShadowView;
	struct PipelineCatalog;
	struct SceneTables;
	struct ForwardTargets;
	struct TargetFormats;
	struct ViewEpochState;
	namespace Draws
	{
		struct PassFrame;
		struct Resources;
		struct SceneBuffers;
		struct ViewFace;
	}

	namespace Api
	{
		enum class DrawFamily : std::uint8_t;
	}

	/** @brief The forward epoch's counters. */
	struct ForwardStats
	{
		std::uint64_t reached = 0, epochs = 0, noColour = 0, noRecording = 0, empty = 0, failed = 0;
		// Epochs that drew the refraction normals, and epochs with refraction slots that did not. Slots stay when their last object goes.
		std::uint64_t refraction = 0, noRefraction = 0;
		std::uint32_t submittedFrame = ~0u;
	};
	/** @brief This frame's colour commit, as a pass outside DCLF's epochs reads it (IndirectDraws::TakeColourCommit). */
	struct ColourCommit
	{
		enum class Missing : std::uint8_t
		{
			None,
			NoCommit,  // no colour commit this frame
			NoShape,   // the selected revision has no colour shape or versions
			Empty,     // the shape draws nothing of the deferred range asked for
			NoOwners,  // no list on the graph's cleanup queue
		};
		std::shared_ptr<const Draws::PassFrame> shape;
		std::shared_ptr<const org::services::NamedVersions> versions;  // the set the colour recording resolved its buffers in
		std::shared_ptr<Draws::Resources> resources;
		// Payload bindings, frame textures and scene content. The reading pass holds them until its execution retires.
		std::shared_ptr<const void> owners;
		Missing missing = Missing::NoCommit;
		explicit operator bool() const { return missing == Missing::None; }
	};

	/**
	 * @brief DCLF's draws: the graph draws the installed scene with GPU-culled indirect draws (or what the CPU culled, Direct/), and the
	 * engine skips what DCLF claims. The one entrance to Render/ for the scene model and the features.
	 *
	 * Each draw point is an epoch, which submits a recording made ahead of time and only writes per-frame data into it.
	 *
	 * Threads: the scene lane resolves lookups and readiness, the snapshot builder makes payloads and revisions, the main thread writes the
	 * cull side effects at Main::Update's entry, and the render thread does the rest. They hand off through latest-wins slots and atomics.
	 */
	class IndirectDraws
	{
	public:
		using Stats = IndirectDrawStats;
		using ShadowNotReady = ShadowViewNotReady;
		using ShadowStats = ShadowDrawStats;

		static IndirectDraws& Get();
		/** @brief Start-up: registers the snapshot builder's rows in the holder table (Snapshot/Holders.h). */
		static bool RegisterHolders();

		/** @brief The shadow phases DCLF can draw. Changes only at setup, on a toggle or a failure. Readable from any thread. */
		std::uint8_t ShadowCapability() const;
		/** @brief Render thread, frame start. */
		void UpdateShadowCapability();
		/**
		 * @brief Render thread, at the start of the shadow maps. Decides whether DCLF draws this render's a_views shadow views, all or none.
		 * None can be drawn until their placements are set up and a revision has recorded the shape.
		 */
		void DecideShadowCoverage(std::uint32_t a_views);
		/** @brief Render thread. What DecideShadowCoverage decided last. */
		bool DrawsShadowViews() const;
		/** @brief Render thread. Whether this render's submitted shadow epoch draws into slice a_slice of depth target a_target. */
		bool DrewShadowSlice(std::int32_t a_target, std::uint32_t a_slice) const;
		/**
		 * @brief Scene lane. What the object waits for in a shadow phase: its pipelines, its alpha-tested diffuse's import or room in the
		 * scene buffers. Empty when it is ready.
		 */
		std::optional<WaitReason> PhaseWait(const SceneTables& a_tables, const Lookups& a_lookups, std::uint32_t a_slot, std::uint8_t a_phase) const;
		/** @brief Scene lane. Whether the object fits the scene buffers the next builds use. One that does not would be drawn by nobody, so it waits. */
		bool FitsScene(const SceneTables& a_tables, std::uint32_t a_slot, bool a_shadow) const;
		/** @brief Scene lane. Changes when the scene buffers grow, so slots waiting for room are retried. */
		std::uint64_t SceneFitSerial() const;
		/** @brief Coordinator, at each pass start. Takes the latest fits. */
		void TakeSceneFit();

		/** @brief Captures the main pass's bindings and viewport. */
		void CaptureMainPass();

		/**
		 * @brief Runs the Z-prepass epoch inside the native depth pass, since everything later that uses depth reads the buffer as it is here.
		 * a_hostedWork runs inside the epoch's execution, so hosted view epochs commit into it.
		 */
		void CaptureDepthPass(const std::function<void()>& a_hostedWork = {});

		/** @brief Runs the colour epoch. Called at the end of the main pass's opaque batches. */
		void ExecuteColour();

		/**
		 * @brief Render thread. Submits the forward epoch, at most once a frame, after this frame's colour commit. True when it drew the
		 * refraction normals, which the caller must then mark for the engine.
		 */
		bool SubmitForward();
		/**
		 * @brief Render thread, after this frame's colour epoch. What a pass outside DCLF's epochs needs to draw deferred range a_range of the
		 * colour commit. Empty in a CPU-driven frame, and when the shape has no bucket of the range.
		 */
		ColourCommit TakeColourCommit(std::uint32_t a_range);

		/** @brief Render thread, frame start. Posts the frame-only inputs that the scene lane's lookups need. */
		void PostLookupInputs();
		/** @brief Scene lane. Resolves pipeline entries from the tables and catalog alone. */
		void ResolveLookups(const SceneTables& a_tables, const PipelineCatalog* a_catalog, Lookups& a_lookups, LookupsResolveState& a_state);
		/** @brief Scene lane. Hands a publication to the snapshot builder, latest wins. a_world: Holders::WorldStamp at the start of its pass. */
		void PostSnapshotWork(std::shared_ptr<const void> a_publication, std::uint64_t a_world);
		/**
		 * @brief Render thread, at a frame end that draws no world after the world ended. Gives the adopted scene back to the builder,
		 * which then lets go of what it kept for it.
		 */
		void LeaveWorld();
		/** @brief Any thread. a_scene left the post and won't be adopted. Counts as SceneTaken, so the next world's scenes are made. */
		void ScenePassedOver(const std::shared_ptr<const void>& a_scene);
		/** @brief Scene lane. Marks frame a_frame's scene pass as done, for the pump's watch and the reports. */
		void NoteScenePassDone(std::uint32_t a_frame);
		/** @brief Any thread. The frame of the newest finished scene pass, 0 before the first. */
		std::uint32_t ScenePassDoneFrame() const;
		/**
		 * @brief Scene lane. Whether the builder took publication a_publication, or there is no builder. The coordinator publishes again only
		 * then, since a newer post would just replace the old one. On false the builder wakes a scene pass when it takes it.
		 */
		bool SnapshotWorkTaken(std::uint64_t a_publication);
		/** @brief Any thread. What the snapshot builder waits for, for a log line. */
		std::string DescribeBuilderWait() const;
		/** @brief Render thread, at Begin. The frame revision took a_scene, adopted or not. Opens the builder's publication gate. */
		void SceneTaken(const std::shared_ptr<const void>& a_scene);
		/** @brief Render thread, inside the adoption point, after the staged builds attached: the frame revision adopts a_scene. */
		void InstallScene(const std::shared_ptr<const void>& a_scene);
		/** @brief Render thread. The frame revision did not adopt a_scene. The builder releases it and makes a new one. */
		void DropScene(const std::shared_ptr<const void>& a_scene, RenderGraph::Frame::Revision::FragmentDrop a_why, std::string_view a_text,
			std::span<const std::uint32_t> a_epochs);
		/** @brief Any thread. How many frames ran at least one DCLF epoch. While it moves, a frame revision with DCLF epochs needs a scene recorded for it. */
		std::uint64_t SceneRecordedFrames() const;
		/** @brief Render thread, after the frame revision's scene step at every Begin. Updates the graph conditions and counts a Begin without a scene. */
		void AfterSceneStep();
		/** @brief Render thread. The adopted snapshot's ScenePublication, or null before the first. */
		std::shared_ptr<const void> AdoptedPublication() const;
		/**
		 * @brief Render thread, after the frame's adoption. The adopted set's frame value buffers (FrameValueBuffer order, then the registered
		 * row sets), empty where the set does not name one yet. Returns the staging that holds any upload to them, null without a set.
		 */
		std::shared_ptr<const FrameValueStaging> AdoptedFrameValues(std::span<FrameValueTarget> a_out) const;
		/** @brief Any thread. The publication a posted scene fragment's value carries. */
		static std::shared_ptr<const void> PublicationOf(const std::shared_ptr<const void>& a_scene);
		/** @brief Any thread. The world a posted scene fragment's value was made for (Snapshot::Holders::WorldStamp). */
		static std::uint64_t WorldOf(const std::shared_ptr<const void>& a_scene);
		/** @brief Render thread, at Present. Ties the frame's pooled versions to its retirement point so they are not reused early. */
		void BindAdopted();
		/** @brief Render thread. Something DCLF's graphs were built for changed after it first drew, which no revision can carry: a tap error. */
		static void NoteInputChanged(std::string_view a_what);
		/** @brief Render thread, frame start. Builds the frame's payload from the installed snapshot. False without one. */
		bool MakeFramePayload();
		/** @brief Render thread, frame start. Posts what the next builds read and the epochs have not posted, and wakes a scene pass. */
		void PostFrameInputs();

		/** @brief The scene's tables, null until EnsureSceneBuffers. Render thread, or main thread at Main::Update's entry. */
		const Draws::SceneBuffers* Scene() const;
		/** @brief Render thread, frame start. Posts the regions whose GPU work is done to the decode lane. */
		void KickVisibilityReadback();
		/**
		 * @brief Main thread at Main::Update's entry, while no cull or job list runs. Writes the decoded kAccumulated bits, which the engine's
		 * main cull would leave on the nodes it saw and game code reads.
		 */
		void WriteAccumulated();
		/** @brief Render thread, when the world ended. Drops the armed regions and undecoded batches, which name the last world's tables. */
		void LeaveWorldVisibility();
		/** @brief Main thread, when the world ended. Drops the last write pass's tables and the writes not yet made. */
		void LeaveWorldWrites();
		/** @brief Main thread. DCLF's last verdict for an owned root, visible if not written yet. */
		bool AccumulatedVerdict(const void* a_root) const;
		/** @brief Main thread. DCLF's verdict for any root it lists, false when it has none. */
		bool AccumulatedVerdictOf(const void* a_root, bool& a_visible) const;
		/** @brief After a camera cut every owned root counts as visible until a batch from a_frame or later. */
		void NoteCameraCut(std::uint32_t a_frame);
		/** @brief Game half. Decides which draw families DCLF draws this frame. One waiting for its pipelines is not drawn. */
		void DecideDrawFamilies(std::uint32_t a_frame);
		/** @brief Any thread. Whether a_family's draws are DCLF's, as the game half last decided. */
		bool DrawFamilyOwned(Api::DrawFamily a_family) const;
		/** @brief Any thread. The families that wait, and those with nothing to draw yet whose pipelines are still to come. A load's hold waits for them. */
		std::uint32_t DrawFamiliesNotReady() const;
		/**
		 * @brief Render thread. The shadow casters that waited for a pipeline at the last shadow commit, while the sun cascades clip at
		 * windows (Extensions::SunCasterRules::windowClip) or the unculled pipelines are kept ready (Extensions::CasterCulling). Else 0.
		 */
		std::uint32_t SunWindowCastersWaiting() const;
		/** @brief The family's pipelines in the adopted revision, or null. A frame owns a family only while these match its catalog. */
		std::shared_ptr<const FamilyPipelines> AdoptedFamilyPipelines(Api::DrawFamily a_family) const;
		/** @brief Render owner, after each adoption: publishes the adopted revision's family pipelines for the game half's decisions. */
		void PublishFamilyRenderState();
		/** @brief Game half, inside DecideDrawFamilies: what PublishFamilyRenderState last published, or null. */
		const FamilyRenderState* FamilyInputs() const;
		// View engine calls. Render thread unless noted.
		const ViewEpochState* ViewState(Api::ViewSetId a_view) const;
		/** @brief The main pass's formats, which view targets follow. */
		const TargetFormats* MainTargetFormats() const;
		/** @brief Sets the view's targets and publishes them for the scene lane. True when they changed. */
		bool SetViewTargets(Api::ViewSetId a_view, const ForwardTargets& a_targets);
		/** @brief Posts the frame inputs a scene revision reads. */
		void PostViewInputs();
		/** @brief Sets the engine's depth range for the view. A positive change is a revision input. */
		void SetViewDepthRange(Api::ViewSetId a_view, float a_range);
		/** @brief The last depth range set for the view, else its shape's default. */
		float ViewDepthRange(Api::ViewSetId a_view) const;
		struct ViewPipelineCounts
		{
			std::uint32_t slots = 0, ready = 0;
		};
		/** @brief Posts and counts the view's forward pipelines for the wanted slots, all when a_wanted is empty. */
		ViewPipelineCounts ResolveViewPipelines(Api::ViewSetId a_view, const SceneTables& a_tables, const PipelineCatalog* a_catalog, std::span<const std::uint8_t> a_wanted);
		/** @brief Resolves the per-face pipelines of a trees view's draw families. Once a frame, after DecideDrawFamilies. */
		void ResolveViewFaces(Api::ViewSetId a_view, bool a_on, const PipelineCatalog* a_catalog);
		void DecideViewFaces(Api::ViewSetId a_view);
		/** @brief The roots (Api::ViewRootBit) whose families' faces draw this frame. All by default. */
		void SetViewRootsShown(Api::ViewSetId a_view, std::uint32_t a_roots);
		/** @brief The lighting techniques (bit = technique) whose slots the view does not draw. A change is a revision input. */
		void SetViewTechniquesLeftOut(Api::ViewSetId a_view, std::uint64_t a_techniques);
		/** @brief The LOD roots (Api::ViewRootBit) the view's faces can draw now. */
		std::uint32_t ViewLodRootsOwned(Api::ViewSetId a_view);
		/** @brief The LOD roots (Api::ViewRootBit) the view can't draw because of pipelines or tables: still to come or grow, or not buildable. */
		struct LodRootGaps
		{
			std::uint32_t waiting = 0, failed = 0;
		};
		LodRootGaps ViewLodRootGaps(Api::ViewSetId a_view) const;
		/** @brief Creates the view's graph resources once the main resources exist. True when they do. */
		bool SetUpView(Api::ViewSetId a_view);
		/** @brief Imports the view's target into the graph. True when imported. */
		bool ImportViewTarget(Api::ViewSetId a_view, ID3D11Texture2D* a_texture = nullptr);
		/**
		 * @brief The colour array an Owned view draws into, in the view's target format and size with a layer per face. Core makes one
		 * without it. Call before the first ImportViewTarget.
		 */
		void SetViewOwnedTarget(Api::ViewSetId a_view, const FrameAnchors::Texture& a_target);
		/** @brief The scene list inputs a view's epoch draws from. */
		struct ViewListed
		{
			std::uint32_t inputs = 0;
		};
		/** @brief The commit a view's epoch draws from. DepthThisFrameTargetAfter: the target is only known at capture (reflection cube). */
		enum class ViewInputsFrom : std::uint8_t
		{
			DepthThisFrame,
			DepthThisFrameTargetAfter,
			ColourThisFrame,
		};
		enum class ViewInputsTaken : std::uint8_t
		{
			Taken,
			Stale,     // the commit is not the frame's, or nothing is listed
			NoTarget,  // the view's resources or its imported target are missing (DepthThisFrame)
		};
		ViewInputsTaken TakeViewInputs(Api::ViewSetId a_view, ViewInputsFrom a_from, ViewListed& a_listed);
		enum class ViewSubmit : std::uint8_t
		{
			Submitted,
			NoRevision,  // the adopted revision has no recording or shape for the epoch
			NoOwners,    // the payloads it draws are not held
			Failed,      // the graph refused the epoch
		};
		/**
		 * @brief Commits a_faces into the view's epoch and submits its recording. A hosted epoch can only be committed inside its host's
		 * commit and returns NoRevision elsewhere.
		 */
		ViewSubmit SubmitViewEpoch(Api::ViewSetId a_view, std::uint32_t a_epoch, const ViewListed& a_listed, std::span<const Draws::ViewFace> a_faces);
		/** @brief An object a view's epoch draws from the frame's inputs. */
		struct ViewDraw
		{
			std::uint32_t object = ~0u;
			std::uint64_t materialVersion = 0;  // moves with the material's record and with what its textures bind, as when streaming swaps a window
			std::array<float, 4> bound{};       // the world bound when first visited: centre and radius
		};
		/** @brief One frame's scene and shape of a view's epoch, for a reader on another thread. */
		struct ViewDrawsCapture;
		/** @brief What the last CaptureViewDraws saw. */
		struct ViewDrawsSeen
		{
			std::weak_ptr<const void> draws, map;
			bool rows = false;  // it had the frame's placements
		};
		/**
		 * @brief The installed scene and the shape the view's epoch draws it with, or null when neither moved since a_seen or no epoch is
		 * covered yet. One made before the frame's placements are in has none, and the next call makes another. Any thread may drop it.
		 */
		std::shared_ptr<const ViewDrawsCapture> CaptureViewDraws(Api::ViewSetId a_view, std::uint32_t a_epoch, ViewDrawsSeen& a_seen) const;
		/** @brief Bounds by object, each kept while the object's slot holds the same geometry with the same vertices. */
		struct ViewBounds
		{
			struct Bound
			{
				const void* geometry = nullptr;  // compared, never read
				std::uint64_t vertices = 0;
				std::array<float, 4> value{};
			};
			std::unordered_map<std::uint32_t, Bound> byObject;
		};
		/**
		 * @brief Visits the objects with all of a_objectFlags (ObjectFlags) that the captured epoch draws, before culling. Scans the whole
		 * input list, so never on the render thread. For objects that don't move: a bound is read once and kept in a_bounds. Returns false when
		 * a bound is not known, whose object is not visited.
		 */
		static bool VisitViewDraws(const ViewDrawsCapture& a_draws, std::uint32_t a_objectFlags, ViewBounds& a_bounds, const std::function<void(const ViewDraw&)>& a_visit);
		/** @brief Render thread, after the frame start decided the coverage. Whether the view's epochs draw its members this frame. */
		bool ViewCovered(Api::ViewSetId a_view) const;
		/** @brief Whether a feature took the view and its targets are published. */
		bool ViewDrawable(Api::ViewSetId a_view) const;
		/** @brief Scene lane. Whether a view's forward pipeline for a pipeline slot was in a_last and is not in a_catalog. */
		bool ForwardPipelineLost(const SceneTables& a_tables, const PipelineCatalog& a_last, const PipelineCatalog* a_catalog, std::size_t a_pipeline) const;
		/** @brief Scene lane. Whether a_slot's pipelines for the view are in a_catalog. */
		bool ViewSlotReady(Api::ViewSetId a_view, const SceneTables& a_tables, const Lookups& a_lookups, const PipelineCatalog* a_catalog, std::uint32_t a_slot) const;

		/** @brief Posts the revision inputs when they moved. Call where such a value is captured outside IndirectDraws. */
		void NoteRevisionInputs();
		/** @brief Render thread, first thing each frame: the only point where the graph is built, so recordings stay valid for a whole frame. */
		void BuildPoint();
		/**
		 * @brief Whether the adopted snapshot covers the main epochs. False is a tap error, unless DCLF does not draw yet or a load screen is
		 * up. Every epoch gets an EpochVerdict; a defect of one the recipe has DCLF cover is a tap error too.
		 */
		bool DecideCoverage();
		/** @brief The coverage inputs and verdicts, for a defect report. */
		std::string CoverageState() const;

		/** @brief The forward epoch's lines and every epoch's defects. Resets their counters. */
		std::string EpochReport();

		/** @brief Starts the shadow frame. Shadow views are captured from here on. */
		void BeginShadowFrame();

		/**
		 * @brief Captures a shadow view with its placement's rasterizer state. Returns why it can't be drawn, empty when it was captured.
		 */
		std::string CaptureShadowView(const ShadowView& a_view);

		/**
		 * @brief One epoch culls casters into every captured shadow view and draws the occlusion maps. Returns the maps drawn. A single epoch
		 * is safe because the slices are only read after Main_RenderShadowMaps.
		 */
		std::uint32_t ExecuteShadowFrame(std::uint32_t a_maps);

		/** @brief Render thread, before the shadow epoch. The camera of occlusion map a_view (Skylighting's sky map, the precipitation mask). */
		void OcclusionView(std::uint32_t a_view, const RE::NiTransform& a_world, const RE::NiFrustum& a_frustum, const std::array<float, 4>& a_port);
		/** @brief Render thread. Whether the shadow epoch can draw occlusion map a_view. a_missing says why not, empty when there is nothing to draw. */
		bool OcclusionReady(std::uint32_t a_view, std::string_view& a_missing) const;

		const ShadowStats& GetShadowStats() const { return shadowStats; }
		void ResetShadowStats() { shadowStats = {}; }

		const Stats& GetStats() const { return stats; }
		CountedFaults TakeCountedFaults() { return std::exchange(stats.faults, {}); }

		~IndirectDraws();

	private:
		friend struct DCLF::Diagnostics::DrawsView;
		IndirectDraws();

		void RunEpoch(bool a_depthOnly);

		struct Impl;
		std::unique_ptr<Impl> impl;
		Stats stats;
		ShadowStats shadowStats;
	};

}
