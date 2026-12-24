#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "SceneRenderer/Api/Views.h"
#include "SceneRenderer/Render/IndirectDrawStats.h"
#include "RenderGraph/Frame/Revision.h"

struct ID3D11Texture2D;

namespace RE
{
	class BSGeometry;
	class NiFrustum;
	class NiPoint3;
	class NiTransform;
}

namespace org::runtime
{
	class IUploadService;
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
	struct Lookups;
	struct FrameValueTarget;
	struct LookupsResolveState;
	struct FamilyPipelines;
	struct FamilyRenderState;
	struct PipelineCatalog;
	struct SceneTables;
	struct ForwardTargets;
	struct TargetFormats;
	struct ToggleSet;
	struct ViewEpochState;
	namespace Draws
	{
		struct MainPayload;
		struct PassFrame;
		struct Resources;
		struct SceneBuffers;
		struct ViewFace;
	}
}

namespace DCLF
{
	namespace TreeInstances
	{
		struct DrawRow;
	}
}

namespace SceneRenderer
{
	namespace Api
	{
		enum class DrawFamily : std::uint8_t;
	}

	/** @brief Counters for an epoch that shares another's shape and is submitted by its owner. */
	struct SharedEpochStats
	{
		std::uint64_t reached = 0, epochs = 0, noSharedPayload = 0, noRecording = 0, empty = 0, failed = 0;
		std::uint32_t submittedFrame = ~0u;
	};
	/** @brief The owner's hooks for submitting a shared epoch. prepare runs on the render thread right before the execution. */
	struct SharedEpochSubmit
	{
		bool (*prepare)(void* a_context, const Draws::Resources* a_resources, const Draws::PassFrame* a_shape) = nullptr;
		void* context = nullptr;
		// True when the shape gives the epoch nothing to draw. The epoch is then skipped entirely, boundary included.
		bool (*empty)(const Draws::PassFrame& a_shape) = nullptr;
		// The epoch holds the CPU pipeline's forward site, so the frame's forward run is handed to it (Direct::ForwardReached).
		bool forwardSite = false;
		// Runs first inside the epoch's commit, where the host's current run is the run its passes recorded at execution see.
		void (*commit)(void* a_context) = nullptr;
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
		// What the reading pass holds until its execution retires: the commit's payload bindings, frame textures and scene content.
		std::shared_ptr<const void> owners;
		Missing missing = Missing::NoCommit;
		explicit operator bool() const { return missing == Missing::None; }
	};
	/** @brief Whether a shared epoch was submitted, and whether its optional part draws. */
	struct SharedEpochResult
	{
		bool submitted = false;
		bool optional = false;
	};

	/**
	 * @brief DCLF's draws. The render graph draws the installed scene with GPU-culled indirect draws, and the engine skips what DCLF claims.
	 *
	 * Each DCLF draw point is an epoch: Z-prepass, colour, forward, shadow views, reflection faces and first person. An epoch
	 * submits a recording made ahead of time and only writes per-frame data into it. Nothing is built during the frame.
	 *
	 * Threads: the scene lane resolves lookups and readiness, the snapshot builder makes payloads and revisions, the main thread
	 * writes the cull side effects at Main::Update's entry, and the render thread does the rest. They hand off through
	 * latest-wins slots and atomics.
	 */
	class IndirectDraws
	{
	public:
		using Skip = DrawSkip;
		using Stats = IndirectDrawStats;
		using ShadowNotReady = ShadowViewNotReady;
		using ShadowStats = ShadowDrawStats;

		void ResetCommitTimings()
		{
			stats.commitUs = {};
			stats.commitEpochs = 0;
		}

		static IndirectDraws& Get();
		/** @brief Start-up: the snapshot builder's rows in the holder table (Snapshot/Holders.h). */
		static bool RegisterHolders();

		/** @brief The shadow phases DCLF can draw. Changes only at setup, on a toggle or a failure. Readable from any thread. */
		std::uint8_t ShadowCapability() const;
		/** @brief Render thread, frame start. Sets up and publishes the shadow capability. */
		void UpdateShadowCapability();
		/** @brief The report line for the shadow capability and its changes since startup. */
		std::string ShadowCapabilityReport() const;
		/** @brief How many shadow views DCLF draws. UINT32_MAX once placements are set up, 0 before that or after a failure. */
		std::uint32_t ShadowViewCapacity();
		/**
		 * @brief Decides whether this render's shadow views can be drawn, before any is covered. Until a revision has recorded the shape, none is.
		 */
		void DecideShadowCoverage();
		/**
		 * @brief Scene lane. Whether the object's shadow pipelines and alpha-tested diffuse are ready for a phase.
		 * a_why gets SetStats::waitingBy's index (7 shadow pipeline, 12 past the scene buffers, 13 diffuse not imported).
		 */
		bool PhaseReady(const void* a_tables, const Lookups& a_lookups, std::uint32_t a_slot, std::uint8_t a_phase, std::uint32_t* a_why = nullptr) const;
		/**
		 * @brief Whether the object fits the scene buffers the next builds use. One that does not would be drawn by nobody, so it waits.
		 * Reads the coordinator's copy of the fits, never the render thread's.
		 */
		bool FitsScene(const void* a_tables, std::uint32_t a_slot, bool a_shadow) const;
		/** @brief Changes when the scene buffers grow, so slots waiting for room are retried. */
		std::uint64_t SceneFitSerial() const;
		/** @brief Coordinator, at each pass start. Takes the latest ahead context and fits. */
		void TakeAheadContext();

		/** @brief Captures the main pass's bindings and viewport for the colour epoch. */
		void CaptureMainPass();

		/**
		 * @brief Runs the Z-prepass epoch inside the native depth pass, writing DCLF's depth into the engine's main depth.
		 *
		 * It runs here because everything later that tests or reads depth uses the buffer as it is at this point.
		 * a_hostedWork runs inside the depth epoch's execution so hosted view epochs commit into it.
		 */
		void CaptureDepthPass(const std::function<void()>& a_hostedWork = {});

		/** @brief Runs the colour epoch at the end of the main pass's opaque batches. */
		void ExecuteColour();

		/**
		 * @brief Submits a shared epoch at its owner's hook, at most once a frame. Only valid after this frame's commit of the epoch it shares with.
		 */
		SharedEpochResult SubmitSharedEpoch(std::uint32_t a_epoch, const SharedEpochSubmit& a_submit);
		/**
		 * @brief Render thread, after this frame's colour epoch. Its commit as a GPU-driven frame's pass outside DCLF's epochs reads it to
		 * draw deferred range a_range: the colour shape, the versions its buffers were resolved in and the owners to hold. Empty in a
		 * CPU-driven frame, and when the shape has no bucket of the range.
		 */
		ColourCommit TakeColourCommit(std::uint32_t a_range);
		/** @brief Returns and resets a shared epoch's counters since the last report. */
		SharedEpochStats TakeSharedEpochStats(std::uint32_t a_epoch);
		/** @brief The shared epochs' report lines. */
		std::string SharedEpochReport();

		/** @brief Render thread, frame start. Posts the frame-only inputs that the scene lane's lookups need. */
		void PostLookupInputs();
		/** @brief Scene lane. Resolves pipeline entries from the tables and catalog alone. Reads no engine or render-thread state. */
		void ResolveLookups(const void* a_tables, const PipelineCatalog* a_catalog, Lookups& a_lookups, LookupsResolveState& a_state);
		/** @brief Hands a publication to the snapshot builder, latest wins. a_world is Holders::WorldStamp at the start of the pass that made it. */
		void PostSnapshotWork(std::shared_ptr<const void> a_publication, std::uint64_t a_world);
		/**
		 * @brief Render thread, at a frame end that draws no world after the world ended (FrameDriver::LeaveWorld). The adopted scene goes
		 * back to the builder, which then lets go of the work, draws and payload it kept for the last world scene.
		 */
		void LeaveWorld();
		/**
		 * @brief Main thread, out of the world. a_scene was taken out of the post and will not be adopted: the builder's gate counts it as
		 * taken, as a Begin's take does (SceneTaken), so it makes the next world's scenes.
		 */
		void ScenePassedOver(const std::shared_ptr<const void>& a_scene);
		/**
		 * @brief Marks frame a_frame's scene pass as done. The builder publishes a payload only for a snapshot the frame will adopt.
		 */
		void NoteScenePassDone(std::uint32_t a_frame);
		/** @brief Any thread. The frame of the newest finished scene pass, 0 before the first. */
		std::uint32_t ScenePassDoneFrame() const;
		/**
		 * @brief Any thread. The sequence of the newest publication the builder has taken, 0 for none and ~0 without a builder.
		 * The coordinator waits for this before publishing again, since a newer post would just replace the old one.
		 */
		std::uint64_t SnapshotWorkTaken() const;
		/** @brief Any thread. What the snapshot builder's last pass left it waiting for, and its publication gate, for a log line. */
		std::string DescribeBuilderWait() const;
		/** @brief Records the age of the oldest event an installed publication carried, for the snapshot report. */
		void NoteEventAdoption(double a_ms, std::uint32_t a_frames);
		/**
		 * @brief Render thread, main thread, at Begin. The frame revision took a_scene, a snapshot the builder posted,
		 * whether it adopts it or not. Opens the builder's publication gate.
		 */
		void SceneTaken(const std::shared_ptr<const void>& a_scene);
		/**
		 * @brief Render thread, inside the adoption point: the frame revision adopts a_scene, alone or with the frame revision it was
		 * recorded against, after its staged builds attached. The scene fragment's install.
		 */
		void InstallScene(const std::shared_ptr<const void>& a_scene);
		/** @brief Render thread. The frame revision did not adopt a_scene. It is released on the builder, which makes a new one. */
		void DropScene(const std::shared_ptr<const void>& a_scene, RenderGraph::Frame::Revision::FragmentDrop a_why, std::string_view a_text,
			std::span<const std::uint32_t> a_epochs);
		/**
		 * @brief Any thread. The frames whose coverage ran at least one DCLF epoch, in the session. While it moves, a frame revision with
		 * DCLF epochs needs a scene recorded for it.
		 */
		std::uint64_t SceneRecordedFrames() const;
		/**
		 * @brief Render thread, after the frame revision's scene step at every main-thread Begin. Updates the graph conditions and counts a
		 * Begin that took no scene. It never waits: a shader reload's rebuilt graphs come with a frame revision (RenderGraph/PipelineVersions.h).
		 */
		void AfterSceneStep();
		/** @brief Render thread. The adopted snapshot's ScenePublication, or null before the first. */
		std::shared_ptr<const void> AdoptedPublication() const;
		/**
		 * @brief Render thread, after the frame's adoption. The adopted set's frame value buffers (FrameValueBuffer order, then the registered row sets), each left
		 * empty when the set does not name it yet.
		 */
		void AdoptedFrameValues(std::span<FrameValueTarget> a_out) const;
		/** @brief The publication a posted scene fragment's value carries. Any thread. */
		static std::shared_ptr<const void> PublicationOf(const std::shared_ptr<const void>& a_scene);
		/** @brief The serial of a posted scene fragment's value, 0 for none. Any thread. */
		static std::uint64_t SerialOf(const std::shared_ptr<const void>& a_scene);
		/** @brief Render thread, at Present. Ties the frame's pooled versions to its retirement point so they are not reused early. */
		void BindAdopted();
		/**
		 * @brief Render thread. What DCLF's graphs and snapshots are built for changed after DCLF first drew.
		 * No revision carries such a change, so it is a tap error (TapError::ClientInputChanged), fatal in development builds.
		 */
		static void NoteInputChanged(std::string_view a_what);
		/** @brief Render thread, frame start. Builds the frame's payload from the installed snapshot. False without one. */
		bool MakeFramePayload();
		/** @brief Render thread, frame start. Posts the resources and fits the next builds need, latest wins. */
		void PostAheadContext();

		/**
		 * @brief The scene's tables, null until EnsureSceneBuffers. Read on the render thread or on the main thread at Main::Update's entry.
		 */
		const Draws::SceneBuffers* Scene() const;
		/** @brief Render thread, frame start. Hands visibility readbacks to the decode task, which is never joined. Writes no engine memory. */
		void KickVisibilityReadback();
		/**
		 * @brief Main thread at Main::Update's entry, while no cull or job list runs. Writes the decoder's kAccumulated results with atomics.
		 * kAccumulated is what the engine's main cull would leave on a node it saw, and game code reads it.
		 */
		void WriteAccumulated(const std::function<bool(const void*)>& a_owned);
		/**
		 * @brief Render thread, when the world ended. The visibility readback's armed regions and undecoded batches name the last world's
		 * tables, and no world frame harvests or decodes them until the next world, so they are let go here.
		 */
		void LeaveWorldVisibility();
		/** @brief Main thread, when the world ended. Lets go of the last write pass's tables and the writes no Main::Update will take. */
		void LeaveWorldWrites();
		/** @brief Main thread. DCLF's last verdict for an owned root, visible if not written yet. Reads no engine memory. */
		bool AccumulatedVerdict(const void* a_root) const;
		/** @brief Main thread. DCLF's verdict for any root it lists, false when it has none. Reads no engine memory. */
		bool AccumulatedVerdictOf(const void* a_root, bool& a_visible) const;
		/** @brief Render thread. After a camera cut every owned root counts as visible until a batch from a_frame or later. */
		void NoteCameraCut(std::uint32_t a_frame);
		/** @brief The visibility readback's report line. */
		std::string VisibilityReport();
		/**
		 * @brief Render thread, game half. Decides which draw families DCLF draws this frame. One waiting for its pipelines is not drawn.
		 */
		void DecideDrawFamilies(std::uint32_t a_frame);
		/** @brief Render thread. Whether a_family's draws are DCLF's this frame. */
		bool DrawFamilyOwned(Api::DrawFamily a_family) const;
		/** @brief Render thread. The draw families whose decision this frame waited for their pipelines. */
		std::uint32_t DrawFamiliesWaiting() const;
		/**
		 * @brief Render thread. While the sun cascades clip their casters at windows (Extensions::SetSunWindowClip) or the unculled
		 * pipelines are kept ready (Extensions::CasterCulling), the shadow casters that waited for a pipeline at the last shadow commit;
		 * else 0.
		 */
		std::uint32_t SunWindowCastersWaiting() const;
		/**
		 * @brief The family's pipelines in the adopted revision, or null. A frame owns a family only while these match its catalog,
		 * so an owned family always has a recording that draws it.
		 */
		std::shared_ptr<const FamilyPipelines> AdoptedFamilyPipelines(Api::DrawFamily a_family) const;
		/**
		 * @brief Render owner, after each adoption: publishes what the families' decisions read of the render side (the adopted
		 * revision's family pipelines). The game half reads the last one published and never waits for a newer one.
		 */
		void PublishFamilyRenderState();
		/** @brief Game half, inside DecideDrawFamilies: the render state as last published, or null before the first. */
		const FamilyRenderState* FamilyInputs() const;
		// View engine calls. Render thread unless noted, and nothing exists before the implementation.
		/** @brief The view's frame state, with its targets, resources and coverage. */
		const ViewEpochState* ViewState(Api::ViewSetId a_view) const;
		/** @brief The main pass's captured formats, which view targets follow. */
		const TargetFormats* MainTargetFormats() const;
		/** @brief Sets the view's targets and publishes them for the scene lane. True when they changed. */
		bool SetViewTargets(Api::ViewSetId a_view, const ForwardTargets& a_targets);
		/** @brief Posts the frame inputs a scene revision reads. */
		void PostViewInputs();
		/** @brief Sets the engine's depth range for the view. A positive change is posted as a revision input. */
		void SetViewDepthRange(Api::ViewSetId a_view, float a_range);
		/** @brief The last depth range set for the view, else its shape's default. */
		float ViewDepthRange(Api::ViewSetId a_view) const;
		/** @brief Publishes whether the main forward pipelines can draw into the view, returning the previous value. */
		bool ExchangeViewForwardCompatible(Api::ViewSetId a_view, bool a_compatible);
		/** @brief Counts from ResolveViewPipelines. */
		struct ViewPipelineCounts
		{
			std::uint32_t slots = 0, ready = 0, programs = 0;
			bool waited = false;
		};
		/** @brief Requests and reads the view's forward pipelines for the wanted slots. An empty a_wanted means every slot. */
		ViewPipelineCounts ResolveViewPipelines(Api::ViewSetId a_view, const SceneTables& a_tables, const PipelineCatalog* a_catalog, std::span<const std::uint8_t> a_wanted,
			bool a_programs = false);
		/** @brief Drops the view's slot pipelines when the view goes off. */
		void DropViewPipelines(Api::ViewSetId a_view);
		/**
		 * @brief Resolves the forward pipelines of the draw families a trees view draws per face. True while one is still pending.
		 * Call once a frame after DecideDrawFamilies.
		 */
		bool ResolveViewFaces(Api::ViewSetId a_view, bool a_on, const PipelineCatalog* a_catalog);
		void DecideViewFaces(Api::ViewSetId a_view);
		/** @brief The roots (Api::ViewRootBit) whose families' faces draw this frame: those the view's engine update adds. All by default. */
		void SetViewRootsShown(Api::ViewSetId a_view, std::uint32_t a_roots);
		/**
		 * @brief The lighting techniques (bit = technique) whose slots the view does not draw. A change is posted as a revision input,
		 * since the revision's view shapes resolve the slots' pipelines. Render thread.
		 */
		void SetViewTechniquesLeftOut(Api::ViewSetId a_view, std::uint64_t a_techniques);
		/** @brief The LOD roots (Api::ViewRootBit) the view's faces can draw now. */
		std::uint32_t ViewLodRootsOwned(Api::ViewSetId a_view);
		/** @brief Creates the view's graph resources once the main resources exist. True when it has them. */
		bool SetUpView(Api::ViewSetId a_view);
		/** @brief Imports the view's target into the graph as its entry describes. True when imported. */
		bool ImportViewTarget(Api::ViewSetId a_view, ID3D11Texture2D* a_texture = nullptr);
		/**
		 * @brief The colour array an Owned view draws into, made by the feature in the view's target format and size with a layer per
		 * face. Without one Core makes it. Call before the first ImportViewTarget.
		 */
		void SetViewOwnedTarget(Api::ViewSetId a_view, const FrameAnchors::Texture& a_target);
		/** @brief The payloads and scene list inputs a view's epoch draws from. */
		struct ViewListed
		{
			std::array<const Draws::MainPayload*, 2> owners{};
			std::uint32_t ownerCount = 0;
			std::uint32_t inputs = 0;
		};
		/**
		 * @brief Which of the frame's commits a view's epoch draws from. DepthThisFrameTargetAfter is for views whose target is only
		 * known at capture, such as the reflection cube.
		 */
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
		 * @brief Commits a_faces into the view's epoch and submits its recording. A hosted epoch can only be committed from inside its host's
		 * commit and returns NoRevision anywhere else. a_nullTextures has a bit per frame texture register (t16 up) left null.
		 */
		ViewSubmit SubmitViewEpoch(Api::ViewSetId a_view, std::uint32_t a_epoch, const ViewListed& a_listed, std::span<const Draws::ViewFace> a_faces,
			std::uint32_t* a_drawn = nullptr, std::array<std::uint64_t, 2>* a_nullTextures = nullptr);
		/** @brief An object a view's epoch draws from the frame's inputs. */
		struct ViewDraw
		{
			std::uint32_t object = ~0u;
			std::uint64_t materialVersion = 0;   // moves with the material's record and with what its textures bind, as when streaming swaps a window
			std::array<float, 4> bound{};        // the world bound when first visited: centre and radius
		};
		/** @brief One frame's scene and shape of a view's epoch, for a reader on another thread. Defined with the views. */
		struct ViewDrawsCapture;
		/** @brief Render thread. What the last CaptureViewDraws saw. */
		struct ViewDrawsSeen
		{
			std::weak_ptr<const void> draws, map;
			bool rows = false;  // it had the frame's placements
		};
		/**
		 * @brief The installed scene and the shape the view's epoch draws it with, or null when neither moved since a_seen, or no epoch is covered yet.
		 * One made before the frame's placements are in has none, and the next call makes another. Costs a few pointer copies. Render thread.
		 * Any thread may drop it: the scene goes back to the snapshot builder, which releases it.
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
		 * @brief Visits the objects with all of a_objectFlags (ObjectFlags) that the captured epoch draws, before culling: a drawable
		 * input of its view bits whose pipeline slot has a bucket. Scans the whole input list. Any thread, never the render thread.
		 * For objects that don't move: a bound is read once and kept in a_bounds. Returns false when a bound is not known, whose object is not visited.
		 */
		static bool VisitViewDraws(const ViewDrawsCapture& a_draws, std::uint32_t a_objectFlags, ViewBounds& a_bounds, const std::function<void(const ViewDraw&)>& a_visit);
		/** @brief Any thread. Whether the view's epochs draw its members this frame. */
		bool ViewCovered(Api::ViewSetId a_view) const;
		/** @brief Whether the view's phase can be drawn, meaning a feature took the view and its targets are published. */
		bool ViewDrawable(Api::ViewSetId a_view) const;
		/**
		 * @brief Scene lane. Whether a_slot's pipelines for the view are in a_catalog. Reads nothing the render thread writes per frame.
		 * a_why: 1 no catalog or targets, 2 forward key not drawable, 3 no key, 4 not in catalog, 5 no Z-prepass group pipeline.
		 */
		bool ViewSlotReady(Api::ViewSetId a_view, const void* a_tables, const void* a_lookups, const PipelineCatalog* a_catalog, std::uint32_t a_slot,
			std::uint32_t* a_why = nullptr) const;

		/** @brief Posts the revision inputs when they moved. Call where such a value is captured outside IndirectDraws. */
		void NoteRevisionInputs();
		/**
		 * @brief Render thread, first thing each frame. The only point where the graph is built, so a frame's recordings stay valid
		 * for that whole frame.
		 */
		void BuildPoint();
		/**
		 * @brief Whether the adopted snapshot covers the main epochs. False only while DCLF does not draw (FrameView::NotDrawingYet) or
		 * under a load screen. Otherwise false is a tap error. Each other uncovered epoch gets an EngineState; an epoch the recipe has
		 * DCLF cover (Recipes::Table::CoveredSegment) with none is a tap error too (TapError::Uncovered).
		 */
		bool DecideCoverage();
		/** @brief The coverage inputs and verdicts as text, for a defect report. */
		std::string CoverageState() const;

		/** @brief The async report lines. Resets their counters. */
		std::string AsyncReport();

		/** @brief Starts the shadow frame. Shadow views are captured from here on. */
		void BeginShadowFrame();

		/**
		 * @brief Captures a shadow view for the shadow epoch. The camera is the view's shadow source's and the rasterizer state its
		 * placement's. a_parabola is a paraboloid's ParabolaParam (radius, side). Returns why it can't be drawn, empty when it was captured.
		 */
		std::string CaptureShadowView(std::uint32_t a_viewId, std::uint32_t a_renderMode, const std::array<float, 2>& a_parabola);

		/**
		 * @brief A sun cascade's map (depth target a_target, slice a_slice) keeps an earlier frame's draw this frame: its view is not
		 * captured. The revisions then record the shadow epoch without the views seen held here too.
		 */
		void HoldShadowView(std::uint32_t a_target, std::uint32_t a_slice);

		/** @brief A captured shadow view's draw values, for the sun trace (SunWatch.cpp). */
		struct ShadowViewTrace
		{
			std::uint32_t viewId = 0, renderMode = 0, targetIndex = 0, slice = 0;
			std::uint32_t x = 0, y = 0, width = 0, height = 0;  // the viewport in its slice
			std::uint32_t casterClass = 0, cullPlaneMask = 0, slot = 0, rasterState = 0;
			float minDepth = 0.0f, maxDepth = 1.0f;
			std::array<float, 3> eye{};
			std::array<float, 16> viewProj{};  // as VS_PerFrame holds it (transposed), relative to eye
			bool hasViewProj = false, sunView = false, focus = false;
		};
		/** @brief The views this frame's shadow epoch has captured so far, as values. Render thread. */
		void TraceShadowViews(std::vector<ShadowViewTrace>& a_out) const;
		/**
		 * @brief The sun trace's slot bits for the views captured from now on: 0 for none, else which five bits of its object slot a
		 * flattened caster's depth carries (1: bits 0-4, 2: 5-9, 3: 10-14; Utility.hlsl, DCLFEyeDelta.w). Render thread.
		 */
		static void SetShadowTraceBits(std::uint32_t a_bits) { shadowTraceBits = a_bits; }
		static std::uint32_t ShadowTraceBits() { return shadowTraceBits; }

	private:
		static inline std::uint32_t shadowTraceBits = 0;

	public:

		/**
		 * @brief Runs one epoch that culls casters into every captured shadow view and draws the occlusion maps. Returns the maps drawn.
		 * One epoch instead of one per view saves CPU, and is safe because the slices are only read after Main_RenderShadowMaps.
		 */
		std::uint32_t ExecuteShadowFrame(std::uint32_t a_maps);

		/**
		 * @brief Render thread. This frame's view of occlusion map a_view (Skylighting's sky map, the precipitation mask) from its camera,
		 * before the shadow epoch draws it.
		 */
		void OcclusionView(std::uint32_t a_view, const RE::NiTransform& a_world, const RE::NiFrustum& a_frustum, const std::array<float, 4>& a_port);
		/**
		 * @brief Render thread. Whether this frame's shadow epoch can draw occlusion map a_view. When not, a_missing names what is
		 * missing, and is empty when the scene holds nothing to draw into a map.
		 */
		bool OcclusionReady(std::uint32_t a_view, std::string_view& a_missing) const;

		const ShadowStats& GetShadowStats() const { return shadowStats; }
		void ResetShadowStats() { shadowStats = {}; }

		const Stats& GetStats() const { return stats; }

		~IndirectDraws();

	private:
		friend struct DCLF::Diagnostics::DrawsView;
		IndirectDraws();

		/** @brief Commits and submits one main epoch, Z-prepass or colour. */
		void RunEpoch(bool a_depthOnly);

		struct Impl;
		std::unique_ptr<Impl> impl;
		Stats stats;
		ShadowStats shadowStats;
	};

}
