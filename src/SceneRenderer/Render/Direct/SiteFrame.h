#pragma once

// What the direct sites' files share: frame slots, cull dispatch and recording helpers. Sites.cpp owns the frame and the main depth,
// colour and forward sites. ShadowSite.cpp, ViewSites.cpp and Families.cpp hold the rest.

#include "SceneRenderer/Api/DeferredRanges.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/RecordLatch.h"
#include "SceneRenderer/Render/Direct/Recorder.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"

#include <rhi.h>

namespace org
{
	class Buffer;
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include <ORGModuleServices/RecordingPools.h>
#include <Render/RunRef.h>
#include <Render/RunSlots.h>

namespace SceneRenderer::Direct::detail
{
	using Clock = std::chrono::steady_clock;
	inline constexpr std::size_t kSites = static_cast<std::size_t>(Site::kCount);

	inline double MicrosecondsSince(Clock::time_point a_start)
	{
		return std::chrono::duration<double, std::micro>(Clock::now() - a_start).count();
	}

	template <class T>
	void Add(T& a_counter, T a_value)
	{
		std::atomic_ref<T>(a_counter).fetch_add(a_value, std::memory_order_relaxed);
	}

	/** @brief One view of a site in a frame, with its cull inputs and culled batches. */
	struct SiteView
	{
		ViewType type = ViewType::Main;
		CullView view;
		bool depthPass = false;
		// A focus mark view's stencil reference, its target's index + 1. 0 for every other view.
		std::uint32_t focusMark = 0;
		// Main colour takes its object words from the depth site's batches, or culls mainView when that site did not run.
		bool colourWords = false;
		CullView mainView;
		const std::vector<ViewBatch>* list = nullptr;
		CulledQueue* queue = nullptr;
		// First person's site also draws the depth run's hosted view, and the two late recordings can run on different threads. The queue
		// has one consumer, so whoever drains it or reads arrived holds this.
		std::mutex consume;
		std::vector<const CulledBatch*> arrived;  // by batch index
		std::uint32_t received = 0;
		// Null uses the run's bindings.
		const RecordBindings* bindings = nullptr;
		// The forward and refraction views, which the view's last cull sorts on the pool (StageView). Null for others.
		RecordBindings* stageBindings = nullptr;
		std::atomic<std::uint32_t> cullJobs{ 0 };
		std::atomic<bool> staged{ false };
		std::vector<StagedForwardDraw> stagedDraws;
		// Opens when the view's culls are all in, and a staged view is sorted.
		std::shared_ptr<RecordLatch> drawable = std::make_shared<RecordLatch>();
	};

	struct FrameSlot;

	/** @brief One site's frame. */
	struct SiteRun
	{
		Site site = Site::Depth;
		FrameSlot* slot = nullptr;
		rhi::Device device;
		std::shared_ptr<const Draws::PassFrame> shape;
		std::shared_ptr<Draws::Resources> resources;
		std::shared_ptr<const CullFrame> cullFrame;  // written only by the dispatch
		RecordBindings bindings, refractionBindings;
		std::vector<SiteView*> views;
		SiteView *main = nullptr, *decal = nullptr, *forward = nullptr, *refractionView = nullptr;
		bool refraction = false;
		SiteView* water = nullptr;  // the water mask's or surface's list
		// False once its epoch was not submitted. A worker may read it while it records the run.
		std::atomic<bool> valid{ true };
		// What the site's file keeps for the run: ShadowState, HostedRun or FirstPersonRun.
		std::shared_ptr<void> state;
		// Opens when its late pass would not wait for any view (SitePass::WhenRecordable). AdoptSiteRun sets what it expects. With marksOnly
		// the run records only its focus marks.
		std::shared_ptr<RecordLatch> recordable = std::make_shared<RecordLatch>();
		// The late passes (SitePart) that have not taken the run yet.
		std::atomic<std::uint32_t> passesLeft{ 1 };
		bool marksOnly = false;
	};

	/** @brief The run a commit kept for its epoch's late passes. */
	struct AdoptedRun
	{
		SiteRun* run = nullptr;
	};

	/**
	 * @brief What a slot holds of one frame. A released slot starts from an empty one, and the old one is destroyed on the pool. Members go in
	 * reverse order, so runs go before their views.
	 */
	struct SlotFrame
	{
		bool used = false;
		bool ownsEpochs = false;        // a CPU frame's. A GPU-driven frame's holds only its forward family and focus marks.
		std::uint64_t retirePoint = 0;  // on the retirement clock, taken at the frame's end
		bool retireNoted = false;
		bool closed = false;  // its GPU work is done: its continuations do nothing
		std::uint32_t sceneFrame = 0;
		bool poolFirstsTaken = false;
		bool depthRan = false;
		// A run of this frame clears and draws the refraction normals, so later ones draw over them.
		bool refractionBegun = false;
		std::shared_ptr<void> viewState, familyState;  // ViewSites.cpp's and Families.cpp's
		// The main list's depth batches, for colour's object words, and what dispatches colour's culls once they are in (colourGate).
		std::function<void()> colourDispatch;
		std::unique_ptr<std::atomic<const CulledBatch*>[]> mainDepth;
		std::size_t mainDepthCount = 0;
		std::shared_ptr<const ViewBatchSet> set;
		std::vector<std::shared_ptr<const void>> holds;
		std::deque<SiteView> views;
		std::deque<SiteRun> runs;
		SiteRun* forwardRun = nullptr;
		// The water mask's and surface's runs, opened by the colour commit.
		std::array<SiteRun*, 2> waterRuns{};
		FrameCounters counters;
	};

	/** @brief Everything a frame's sites made, kept until the frame's submissions have retired, and the memory the slot's next frame uses again. */
	struct FrameSlot : SlotFrame
	{
		std::vector<CullArena> arenas;                     // per pool worker
		std::vector<std::unique_ptr<CulledQueue>> queues;  // reused, because an EventQueue's ring is never freed
		std::size_t queuesUsed = 0;
		// The pool's first indices after the frame's first drawing commit.
		std::vector<std::uint32_t> poolFirsts;
		// What poolFirsts was taken from. The same geometry and pool serial give the same firsts, so a steady scene keeps them.
		std::uint64_t poolFirstsGeometry = 0;
		std::uint64_t poolFirstsSerial = 0;
		std::uint32_t poolFirstsStale = 0;
		std::shared_ptr<ForwardRows> forwardRows;
		std::atomic<std::uint32_t> mainDepthPending{ 0 };
		std::atomic<int> colourGate{ 0 };
		// Pool work still running for this slot's frame. The slot is released only once none is left, and a continuation that starts after
		// the slot moved on does nothing.
		std::atomic<std::uint32_t> outstanding{ 0 };
		std::atomic<std::uint64_t> generation{ 0 };
		// Written by cull jobs and read by the GPU until the frame retires, for a frame that ownsEpochs. A frame that needs more grows it, and
		// its overflow draws directly.
		std::shared_ptr<org::Buffer> drawBuffer;
		IndirectBuffer indirect;
		std::atomic<std::uint32_t> drawCursor{ 0 };
	};

	struct State
	{
		rhi::Device device;
		// Never destroyed, since a continuation may still name one.
		std::vector<std::unique_ptr<FrameSlot>> slots;
		FrameSlot* current = nullptr;
		SiteRun* pending = nullptr;    // the site the running epoch body opened
		SiteRun* handedOff = nullptr;  // a GPU-driven frame's forward run, on its way to its epoch's commit
		// By the epoch's run, since the late pass can record when the render thread has already opened the next site. The last late pass
		// (SiteRun::passesLeft) clears the entry.
		org::RunSlots<AdoptedRun> siteRuns;
		bool wasCpu = false;
		WindowCounters window;
		std::array<std::uint32_t, kViewTypes> lastDrawn{};
		rhi::CommandSignaturePtr indirectSignature;  // one indexed draw at a draw record's stride, read past its prefix
		rhi::CommandSignaturePtr rowsSignature;      // with bound rows, a record's rows and its draw
		// D3D12 below Shader Model 6.8 needs one per layout: the instance word, then the indexed draw. Made before the first slot has a draw
		// buffer, and only read after.
		std::array<LayoutSignature, 2> layoutSignatures{};
	};

	State& S();

	/** @brief A run with only the frame's parts. */
	SiteRun& NewBareRun(FrameSlot& a_slot, Site a_site);
	/** @brief A main site's run with the commit's shape, resources and bindings. */
	SiteRun& NewRun(FrameSlot& a_slot, Site a_site, const MainCommitInputs& a_inputs);
	SiteView& NewView(FrameSlot& a_slot, SiteRun& a_run, ViewType a_type, const CullView& a_view, bool a_depthPass);
	/** @brief Render thread. Takes the pool's first indices once a frame, without slots whose geometry is no longer the set's. */
	void TakePoolFirsts(FrameSlot& a_slot, const Draws::IndexPool* a_pool);
	/** @brief Marks the run its epoch body opened. */
	void SetPending(SiteRun& a_run);
	/**
	 * @brief Render thread. Hands a_run to the late pass of a GPU-driven frame's epoch, which waits for the run's culls. Returns false and
	 * draws nothing when no upload job publishes the frame's CullFrame (CullFramePromised): it would wait for a later frame, while frame
	 * start waits on this frame's GPU work.
	 */
	bool HandOffRun(SiteRun& a_run);
	/** @brief Render thread. HandOffRun without its checks. The culls of a_run's views must already be dispatched. */
	void HandOffRunNow(SiteRun& a_run);

	/** @brief Any thread. Dispatches a_view's culls on DCLF's pool, never on the caller. */
	void DispatchCulls(FrameSlot& a_slot, SiteRun& a_run, SiteView& a_view, const std::shared_ptr<const CullFrame>& a_frame);

	/** @brief Any thread. Runs a site's dispatches as one frame-critical pool task, so the caller wakes one worker instead of one per cull job. */
	void DispatchSiteCulls(FrameSlot& a_slot, std::function<void()> a_dispatch);

	/** @brief Runs a_then when the cull frame is published, unless the slot moved to another frame first. */
	template <class Then>
	void OnCullFrame(FrameSlot& a_slot, Then a_then)
	{
		const std::uint64_t generation = a_slot.generation.load(std::memory_order_acquire);
		AfterCullFrame(a_slot.sceneFrame, [slot = &a_slot, generation, then = std::move(a_then)](const std::shared_ptr<const CullFrame>& a_frame) {
			slot->outstanding.fetch_add(1, std::memory_order_seq_cst);
			if (slot->generation.load(std::memory_order_seq_cst) == generation)
				then(a_frame);
			slot->outstanding.fetch_sub(1, std::memory_order_acq_rel);
		});
	}
	/** @brief Culls the run's views with the cull frame once it is published, except the marks of a marksOnly run, which culls them itself. */
	void CullWithFrame(FrameSlot& a_slot, SiteRun& a_run);

	inline bool DrawsIndirect(const SiteRun& a_run, const SiteView& a_view)
	{
		// A reused slot can still have the draw buffer of an earlier CPU frame.
		if (!a_run.slot->ownsEpochs || !a_run.slot->indirect.mapped)
			return false;
		switch (a_view.type) {
		case ViewType::Main:
		case ViewType::Sun:
		case ViewType::Spot:
		case ViewType::Point:
		case ViewType::SkyOccluder:
		case ViewType::PrecipOccluder:
			return true;
		default:
			// Ordered streams, and sets with a depth pass (first person), whose colour draws its depth view's batches with other words.
			return IsViewSetType(a_view.type) && DrawsOwnTarget(a_view.type);
		}
	}

	/** @brief Waits for batch a_index and keeps later ones that arrive. */
	const CulledBatch& Await(SiteRun& a_run, SiteView& a_view, std::size_t a_index);
	std::vector<const CulledBatch*> AwaitAll(SiteRun& a_run, SiteView& a_view);
	/** @brief Any thread, after a forward list's culls. Points a_bindings at the slot's sort rows, or none when not filled. */
	void TakeSortRows(FrameSlot& a_slot, RecordBindings& a_bindings);

	/** @brief Records a view's pass, each batch as it arrives. Returns the batches in list order. */
	std::vector<const CulledBatch*> RecordViewPass(rhi::CommandList& a_list, SiteRun& a_run, SiteView& a_view, rhi::PassBeginInfo a_begin, RecordBindings const& a_bindings);

	/** @brief The faces of a hosted view that draws into its own target. */
	template <class Target>
	struct FaceTargets
	{
		ViewType type = ViewType::ViewSetFirst;
		std::vector<Target> colours;  // by face
		Target depth{};               // one for all faces
	};

	/** @brief What a site pass draws into, by Target: the views its declaration names, or what a recording resolved them to. */
	template <class Target>
	struct TargetsOf
	{
		// The main colours or first person's two; the forward targets, then the refraction normals; the depth site's ID targets, by draw
		// family. A target the graph does not have is empty.
		std::vector<Target> colours;
		Target depth{};
		std::array<std::vector<Target>, Draws::kShadowDepthTargets> slices;  // the shadow site's, by map and slice
		std::vector<FaceTargets<Target>> faces;                              // the depth site's
	};
	using SiteTargets = TargetsOf<Attachment>;

	/** @brief A rendering's rectangle and depth range. */
	struct Area
	{
		std::uint32_t x = 0, y = 0, width = 0, height = 0;
		float minDepth = 0.0f, maxDepth = 1.0f;
	};

	/**
	 * @brief One rendering of a site. It loads and stores every attachment, unless the caller changes that before begin is used. Not
	 * copyable, because begin points into it.
	 */
	struct SiteRendering
	{
		std::array<rhi::ColorAttachment, std::max(Draws::kColorTargets, Api::kDeferredRangeTargets)> colours{};
		rhi::DepthAttachment depth{};
		rhi::PassBeginInfo begin{};

		SiteRendering(const char* a_name, std::span<const Attachment> a_colours, const Attachment& a_depth, const Area& a_area);
		SiteRendering(const SiteRendering&) = delete;
		SiteRendering& operator=(const SiteRendering&) = delete;

		/** @brief Starts at the far plane. */
		void ClearDepth();
	};
	/**
	 * @brief Records a deferred range's pass, for both pipelines. A full barrier comes first, because another epoch wrote what a_draws
	 * reads and the stage's pass declares none of it. Leaves the stencil reference at 0.
	 */
	void RecordRangePass(rhi::CommandList& a_list, const SiteRendering& a_pass, const std::function<void()>& a_draws);
	/** @brief The main view's rectangle and depth range, for a main site's run. */
	Area MainArea(const SiteRun& a_run);

	/** @brief What one pass records of its site's run. First person's epoch has two passes, since the membranes come between them. */
	enum class SitePart : std::uint8_t
	{
		Whole,
		Colour,   // first person's buckets, in a CPU-driven frame
		Forward,  // first person's forward part and its refraction normals
	};

	/**
	 * @brief From a site epoch's late pass: records a_part of the site's draws of epoch run a_run, if any, after a full barrier, because
	 * the CPU pipeline's passes write memory the graph does not track.
	 */
	void RecordExecutingSite(Site a_site, rhi::CommandList& a_list, const org::RunRef& a_run, const SiteTargets& a_targets, SitePart a_part);

	/** @brief Committing thread, after the commit. Calls a_ready once the site's run waits for no view: at once, or on the worker that finishes the last. */
	void WhenSiteRecordable(Site a_site, const org::RunRef& a_run, std::function<void()> a_ready);

	void RecordShadowSite(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets);
	void RecordHostedDepthViews(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets);
	/** @brief Begins a rendering of the refraction normals. a_clear, for the frame's first, clears them as the engine's RENDER_NORMAL_CLEAR does. */
	void BeginRefractionNormals(rhi::CommandList& a_list, const Attachment& a_target, const Attachment& a_depth, const Area& a_area, bool a_clear, const char* a_name);
	void RecordFirstPersonSite(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets, SitePart a_part);
	void PrepareFamilies(FrameSlot& a_slot, SiteRun& a_run, const MainCommitInputs& a_inputs);
	void RecordFamilies(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets, bool a_depthPass);
}
