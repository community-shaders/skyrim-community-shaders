#pragma once

// RenderGraphRuntime's state (RenderGraphRuntime::Impl) and the helpers its files share. Only the RenderGraphRuntime*.cpp
// files include it. Each Impl member is defined in the file of its job: queue submissions and stream order in
// RenderGraphRuntimeSubmit.cpp, epoch emission in RenderGraphRuntimeStream.cpp, GPU timings in RenderGraphRuntimeTiming.cpp,
// labels in RenderGraphRuntimeEpochs.cpp, and DXVK's teardown callback in RenderGraphRuntime.cpp.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraphRuntime.h"

#include "Aftermath.h"
#include "RenderGraph/PipelineCache.h"
#include "DxvkExports.h"
#include "DxvkLoader.h"
#include "Features/Upscaling/DXVKInteropInterfaces.h"
#include "Globals.h"
#include "Profiler.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/Transients.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Targets/EngineTargets.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/GpuTimingSource.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/Relocation/DxvkSource.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "Utils/Switches.h"
#include "Features/RemoteControl/GpuTimestamps.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "State.h"
#include "Utils/SharedShaderStore.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/Runtime/IUploadService.h>
#include <Render/Runtime/OpenRenderGraphSettings.h>
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/PipelineVersions.h"
#include "Utils/Align.h"
#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/PipelineRegistry.h>
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
#include <ORGModuleServices/ShaderCompiler.h>
#endif
#include <Render/RenderGraph/RenderGraphTypes.h>
#include <Render/RenderGraph/RhiExecution.h>
#include <Resources/Mover.h>
#include <Resources/RangePool.h>
#include <Resources/Relocation.h>
#include <Resources/Resource.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <array>
#include <atomic>
#include <bit>
#include <filesystem>
#include <semaphore>
#include <unordered_map>

#include <ORGModuleServices/Async/InboxQueue.h>
#include <map>
#include <mutex>
#include <chrono>
#include <cstring>
#include <deque>
#include <thread>
#include <vector>

#include <fmt/ranges.h>

namespace RenderGraph::RuntimeDetail
{
	/**
	* @brief A graph fault in graph mode ends the game. The engine's draws are withheld there and nothing else draws the frame.
	* Outside graph mode (CS_ORG=0 or features, native D3D11, VR) the graph stays off and the game runs on D3D11.
	*/
	[[noreturn]] void FaultIsFatal(std::string_view a_what);
}

// The runtime's members name it unqualified.
using RenderGraph::RuntimeDetail::FaultIsFatal;

struct RenderGraphRuntime::Impl
{
	winrt::com_ptr<IDXGIVkInteropDevice> interop;
	PFN_dxvkCreateBufferFromVkBuffer createBufferFromVkBuffer = nullptr;
	// Guest mode has every DXVK export: DxvkLoader stops graph mode without one. Native mode has none of them.
	PFN_dxvkCreateTextureFromVkImage createTextureFromVkImage = nullptr;
	PFN_dxvkCreateTextureFromVkImageWithData createTextureFromVkImageWithData = nullptr;
	// ReleaseAfterD3D11: owners held until an event query issued after their release completes, oldest first.
	struct D3D11Release
	{
		winrt::com_ptr<ID3D11Query> query;
		std::shared_ptr<const void> owner;
	};
	std::deque<D3D11Release> d3d11Releases;
	// Guest mode EmitCommands wrappers, released at frame end behind the frame's work.
	// A release query issued at the call would land inside a stage's window in DXVK's stream.
	std::mutex frameEndLock;
	std::vector<std::shared_ptr<const void>> frameEndReleases;
	// Native mode has no DXVK. An owner is freed once every graph submission made before its release completes.
	bool native = false;
	// Work on the graphics queue that the host does not number must also finish before the owner goes.
	struct NativeRelease
	{
		std::uint64_t submissions = 0;
		rhi::QueueProgress queue{};
		std::shared_ptr<const void> owner;
	};
	std::deque<NativeRelease> nativeReleases;
	// Services the queue's head has waited for, to log a head that never goes.
	std::uint64_t nativeHeadWaits = 0;
	std::atomic<std::uint64_t> retiredSubmissions{ 0 };
	PFN_dxvkSetDeviceTeardownCallback setTeardownCallback = nullptr;
	PFN_dxvkEnqueueInteropSubmission enqueueSubmission = nullptr;
	// An epoch's submissions go to DXVK as one enqueue.
	PFN_dxvkEnqueueInteropSubmissions enqueueSubmissions = nullptr;
	PFN_dxvkGetInteropResourceInfo getResourceInfo = nullptr;
	PFN_dxvkGetInteropResourceInfos getResourceInfos = nullptr;
	// Pinless imports.
	PFN_dxvkTrackInteropResources trackResources = nullptr;
	PFN_dxvkUntrackInteropResources untrackResources = nullptr;
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
	std::unique_ptr<org::services::ShaderCompiler> shaderCompiler;
#endif
	PFN_vkQueueSubmit2 queueSubmit2 = nullptr;
	PFN_dxvkEmitExternalCommands emitExternalCommands = nullptr;
	PFN_dxvkEmitDeferredExternalCommands emitDeferredExternalCommands = nullptr;
	PFN_vkGetDeviceProcAddr deviceProcAddr = nullptr;
	VkDevice adoptedDevice = VK_NULL_HANDLE;
	// DXVK's compute-only queue, the graph's alone (DXVK and Streamline's interposer never use it). Only the compute
	// submitter submits to it. Submissions to ORG's own queues (compute, copy, upload) go through SubmitOwnQueue.
	VkQueue computeQueue = VK_NULL_HANDLE;
	// DXVK's lock around its own vkQueueSubmit calls, never held across a present. A submission beside one of DXVK's loses
	// the device (a page fault at 0), but DXVK's submission lock (LockSubmissionQueue) is held through
	// its presents, and frame generation's present waits there for the frame's GPU work, which may wait for a compute batch
	// or an upload still to be submitted (render-graph.md, "Frame generation").
	PFN_dxvkLockQueueSubmissions lockQueueSubmissions = nullptr;
	// BasicRHI's copy queue: DXVK's spare transfer queue, the graph's alone, or null (the copy kind aliases the graphics queue).
	// Never shared with the uploader, where a batch waiting on the GPU would hold back the uploads behind it. DXVK's own
	// transfer queue cannot be shared at all.
	VkQueue copyQueue = VK_NULL_HANDLE;
	// DXVK's upload queue, offered to BasicRHI for ORG's upload service. It needs no order against DXVK's stream,
	// because it only writes resources that become current after its copies complete. Only the uploader submits to it
	// (SubmitOwnQueue).
	VkQueue uploadQueue = VK_NULL_HANDLE;

	// A submission to one of ORG's own queues: under DXVK's lock around its submissions, which also orders ORG's own threads.
	VkResult SubmitOwnQueue(VkQueue a_queue, const VkSubmitInfo2& a_submit);
	// DXVK's stream signals streamPoint at each epoch's place in it. Each of the compute and copy queues' first submission of the
	// epoch waits for it, and the stream waits for both queues after the epoch. That wait uses computeExit or copyExit, never graph
	// timelines, because a rebuild destroys those while DXVK may still hold the wait.
	VkDevice vkDevice = VK_NULL_HANDLE;
	VkSemaphore streamPoint = VK_NULL_HANDLE;
	uint64_t streamPointValue = 0;  // render thread: the last value an epoch took
	uint64_t emittedEntry = 0;      // render thread: the last emitted epoch's
	uint64_t flushedEntry = 0;      // render thread: emittedEntry at the last FlushPendingStreamWork
	uint64_t signalledEntry = 0;    // DXVK's CS thread: the last value it signalled
	VkSemaphore computeExit = VK_NULL_HANDLE;
	uint64_t computeExitValue = 0;  // the submission thread's
	VkSemaphore copyExit = VK_NULL_HANDLE;
	uint64_t copyExitValue = 0;

	struct EpochStream;  // below ComputeSubmitter
	// Render thread: the open epoch's, from its start until it is emitted.
	std::shared_ptr<EpochStream> epochStream;
	// The host, for the queue hook while the host's submission thread finishes tickets, its last ones at the host's destruction too.
	std::atomic<org::GraphHost*> finishingHost = nullptr;

	// Open from ExecuteExternalEpoch until EmitExternalEpoch or CloseExternalEpoch emits it. Render thread.
	bool externalOpen = false;
	std::shared_ptr<org::ExternalEpochExecution> externalExecution;
	std::shared_ptr<EpochStream> externalOuter;  // the stream it replaced (OpenEpochStream)
	// Open while an epoch's BeforeGpuWork commits the stages due before it (TryExecuteEpoch). Their tickets are submitted as
	// before, and their execution is emitted with the epoch's.
	bool joinOpen = false;
	// AfterEmission's work for the joined epochs, run once the outer epoch is emitted (or failed).
	std::vector<std::function<void()>> afterEmission;
	const char* externalLabel = "";

	// The stream-order guard. DXVK waits at the start of a submission and signals at its end, so waiting on off-stream work that
	// waits for the current list's signal would hang the GPU. The guard flushes first. Readers on other threads take streamOrderMutex.
	struct StreamPoint
	{
		VkSemaphore semaphore = VK_NULL_HANDLE;
		std::uint64_t value = 0;
	};
	// A semaphore DXVK's stream signals. open is the highest value signalled in DXVK's current command list. closed is the
	// highest value signalled in a list that has ended.
	struct StreamSignal
	{
		VkSemaphore semaphore = VK_NULL_HANDLE;
		std::uint64_t open = 0;
		std::uint64_t closed = 0;
	};
	// A compute or copy queue submission. dependencies holds, per semaphore, the highest value this submission or an earlier one
	// on its queue waits for. The queue runs its submissions in order, so a wait for this one is a wait for those too.
	struct OffStreamSubmission
	{
		std::uint64_t serial = 0;
		bool copy = false;
		std::vector<StreamPoint> signals;
		std::vector<StreamPoint> dependencies;
	};
	struct StreamEvent
	{
		std::uint64_t serial = 0;
		const char* kind = "";
		const char* label = "";
		std::uint64_t detail = 0;  // the off-stream submission's serial, or the segment's index
		std::uint8_t waits = 0;
		std::uint8_t signals = 0;
		bool truncated = false;
		std::array<StreamPoint, 10> points{};  // the waits first, then the signals
	};
	static constexpr std::size_t kOffStreamKept = 128;
	static constexpr std::size_t kStreamEvents = 512;
	mutable std::mutex streamOrderMutex;
	std::vector<StreamSignal> streamSignals;
	std::vector<VkSemaphore> offStreamSemaphores;          // every semaphore a compute or copy submission signalled
	std::deque<OffStreamSubmission> offStreamSubmissions;  // the latest kOffStreamKept of both queues, oldest first
	std::array<std::vector<StreamPoint>, 2> queueDependencies;  // the running maximum of each queue's waits: compute, copy
	std::uint64_t offStreamSerial = 0;
	std::unique_ptr<std::array<StreamEvent, kStreamEvents>> streamEvents = std::make_unique<std::array<StreamEvent, kStreamEvents>>();
	std::uint64_t streamEventCount = 0;
	std::uint64_t guardFlushes = 0;
	std::uint64_t guardUnordered = 0;
	std::uint32_t guardLogged = 0;

	static void RaiseTo(std::vector<StreamPoint>& a_points, VkSemaphore a_semaphore, std::uint64_t a_value);

	// The caller holds streamOrderMutex.
	template <class Wait, class Signal>
	void RecordStreamEventLocked(const char* a_kind, const char* a_label, std::uint64_t a_detail, std::span<const Wait> a_waits, std::span<const Signal> a_signals);

	void RecordStreamEvent(const char* a_kind, const char* a_label, std::uint64_t a_detail = 0);

	// The caller holds streamOrderMutex.
	StreamSignal& StreamSignalLocked(VkSemaphore a_semaphore);

	// DXVK's current command list ended (a flush): every value signalled in it is closed.
	void NoteStreamClosed(const char* a_kind, const char* a_label);

	// A submission enqueued in DXVK's stream. DXVK ended its command list first, and the submission is one of its own.
	void NoteEnqueued(const char* a_kind, const char* a_label, std::span<const VkSemaphoreSubmitInfo> a_waits, std::span<const VkSemaphoreSubmitInfo> a_signals);

	// External commands joined DXVK's current command list. Their signals stay open until the list ends.
	void NoteExternalCommands(const char* a_label, std::span<const RenderGraphRuntime::ExternalCommandsWait> a_waits,
		std::span<const RenderGraphRuntime::ExternalCommandsWait> a_signals);

	// A compute or copy queue submission, as the hook hands it to its submitter.
	void NoteOffStream(bool a_copy, std::span<const VkSemaphoreSubmitInfo> a_waits, std::span<const VkSemaphoreSubmitInfo> a_signals);

	/** Render thread. Ends DXVK's command list when a wait would otherwise wait on its own list. Logs waits that can never be met. */
	void GuardStreamWaits(std::span<const RenderGraphRuntime::ExternalCommandsWait> a_waits, const char* a_label);

	// A semaphore's name for the telemetry: the stream's own, the frame-wait timeline, a host timeline (t<index>), else its handle.
	std::string SemaphoreName(VkSemaphore a_semaphore) const;

	std::string DescribeStreamOrder(std::size_t a_events) const;

	/**
	* Submits a queue's batches on a thread of its own, since vkQueueSubmit2 costs the render thread microseconds per call.
	* A failure disables the graph at the next epoch.
	*/
	struct ComputeSubmitter
	{
		struct Batch
		{
			VkQueue queue = VK_NULL_HANDLE;
			std::vector<VkSemaphoreSubmitInfo> waits, signals;
			std::vector<VkCommandBufferSubmitInfo> commandBuffers;
			bool stop = false;
		};
		org::async::InboxQueue<Batch> batches;
		std::counting_semaphore<> available{ 0 };
		std::atomic<std::uint64_t> pushed{ 0 }, submitted{ 0 };
		std::atomic<VkResult> failure{ VK_SUCCESS };
		std::thread thread;

		// Each batch carries its waits: the GPU waits, never this thread. The queue is the graph's alone.
		void Start(Impl& a_impl, const wchar_t* a_name);
		void Push(Batch&& a_batch);
		/** @brief Waits until every batch pushed so far is submitted (teardown). */
		void Flush();
		~ComputeSubmitter();
		void Stop();
	};
	ComputeSubmitter computeSubmitter;
	ComputeSubmitter copySubmitter;

	// One epoch's way through DXVK's stream (guest mode). The render thread makes it when the epoch starts, and the epoch's tickets
	// carry it (GraphHost::SetSubmissionContext). The queue hook fills it in on the submission thread while that thread finishes
	// them. DXVK's CS thread reads it once the epoch's execution is finished (EmitEpoch).
	struct EpochStream
	{
		uint64_t entry = 0;  // the streamPoint value signalled at the epoch's place
		bool computeEntered = false;
		bool copyEntered = false;
		std::vector<VkSemaphoreSubmitInfo> tail;   // the compute and copy queues' last exit values
		std::vector<VkSemaphoreSubmitInfo> waits;  // scratch for an entry submission's waits
	};
	PFN_vkDestroySemaphore destroySemaphore = nullptr;
	PFN_vkWaitSemaphores waitSemaphores = nullptr;
	// A timeline DXVK's stream signals with each paced frame's number. Lives as long as the device, since its last signal may still be queued.
	VkSemaphore framePace = VK_NULL_HANDLE;
	uint64_t framePaceValue = 0;  // the last value enqueued
	uint64_t framePaceWaits = 0, framePaceWaited = 0;  // waits that blocked, and their total time (us)
	uint32_t frameLatency = 2;    // CS_FRAME_LATENCY
	bool framePaceSignalled = false;  // this frame enqueued one
	std::vector<std::function<void()>> presentWaits;  // WaitBeforePresent: the next present's, render owner only
	std::shared_ptr<rhi::DevicePtr> device = std::make_shared<rhi::DevicePtr>();
	// The kept recordings' timestamp mode chosen at startup, and whether the profiler's consumers have it per pass now
	// (FollowProfilerTimestamps). profilerIdleFrames counts frames since the profiler was last active.
	org::RecordingTimestampMode startupTimestampMode = org::RecordingTimestampMode::Off;
	bool timestampModeForced = false;  // CS_ORG_RECORDING_TIMESTAMPS was set: the profiler leaves the mode alone
	bool profilerTimestamps = false;
	std::uint32_t profilerIdleFrames = 0;
	// ORG's runtime on the adopted device: outlives the host, goes before the device.
	std::shared_ptr<org::Runtime> orgRuntime;
	std::unique_ptr<org::GraphHost> host;
	// Closed after the host, since the host commits its moves, and before the runtime it allocates from.
	std::shared_ptr<org::RangePool> geometry;
	// The host's structural builds, off the render thread. Destroyed before the host, so its thread stops and its graphs drop first.
	std::unique_ptr<RenderGraph::BuildManager> builds;
	std::shared_ptr<rhi::TimelinePtr> frameWaitTimeline;  // FrameWaitTimeline
	// Any device timeline, for NativeTimelinePoint. The frame-wait timeline cannot serve, since devices without a transfer family lack it.
	rhi::TimelinePtr nativeTimelines;
	std::uint64_t copiesBusyLogged = 0; // segments whose published copies were all busy, logged once each

	// The thread that drives the D3D11 immediate context (the one running epochs).
	// Its submissions go into DXVK's command stream; other threads submit directly.
	std::atomic<DWORD> streamThread = 0;
	// Submissions handed to DXVK's stream, and how many of those reached the queue.
	std::atomic<uint64_t> streamEnqueued = 0;
	std::atomic<uint64_t> streamSubmitted = 0;

	// RenderGraphRuntime::InStreamEpochs: the async epochs executed in DXVK's own command stream.
	std::vector<std::uint32_t> inStreamEpochs;
	std::uint64_t submittedSegments = 0;  // since TakeSubmittedSegments

	// With enqueueSubmissions, the hook's submissions are copied here and sent to DXVK together at the epoch's end.
	// The submit info is only valid during the call. Nothing waits on them on the CPU before then.
	struct PendingSubmit
	{
		std::vector<VkSemaphoreSubmitInfo> waits;
		std::vector<VkCommandBufferSubmitInfo> commandBuffers;
		std::vector<VkSemaphoreSubmitInfo> signals;
	};
	bool batching = false;
	std::vector<PendingSubmit> pendingSubmits;  // [0, pendingCount) in use; capacity kept across epochs
	std::size_t pendingCount = 0;
	std::vector<VkSubmitInfo2> pendingInfos;

	// Hands the epoch's collected submissions to DXVK as one enqueue. False when DXVK rejected them.
	bool FlushPendingSubmits(const char* a_label);

	// ORG's pass timestamps per segment. Each run's segment is kept by frame number until its timestamps return.
	static constexpr std::size_t kSegments = static_cast<std::size_t>(Segment::Count);
	// Indexed by host frame number. The ring holds far more runs than are ever in flight.
	static constexpr std::size_t kSegmentRing = 2048;
	static_assert(kSegmentRing >= 4 * (RenderGraphRuntime::kRunCapacity + kSegments));
	struct PassTime
	{
		double inclusiveMs = 0.0;
		double exclusiveMs = 0.0;
	};
	struct SegmentTime
	{
		std::map<std::string, PassTime> passes;
		double spanMs = 0.0;
		std::uint32_t epochs = 0;
	};
	// Written by the render thread, read when timestamps return, on the host's thread with async epochs.
	std::array<std::atomic<Segment>, kSegmentRing> frameSegments{};
	// The frame each host frame's epoch ran in while a timestamp trace collects. 0 when not collected.
	std::array<std::atomic<std::uint64_t>, kSegmentRing> frameTimestampFrames{};
	// Pacing measurement. Each host frame's begin frame (RenderGraph::FrameClock), and how far Begin ran ahead.
	std::array<std::atomic<std::uint64_t>, kSegmentRing> frameGameFrames{};
	// The render frame (State::frameCount) each host frame was submitted in: the profiler adds its pass times to that frame.
	std::array<std::atomic<std::uint64_t>, kSegmentRing> frameRenderFrames{};
	std::array<std::uint64_t, 10> aheadCounts{};
	std::uint64_t aheadPeak = 0, aheadPeakSession = 0, aheadFrames = 0;
	std::array<SegmentTime, kSegments> segmentTimes{};
	// Per segment, each profiler name its timed epochs reported and how many of them since left it out. A segment can run
	// several epochs a frame with different passes (Interface, ImageSpace, EngineDraws), so a pass counts as stopped only
	// after kStoppedEpochs of them. It is then marked skipped, so its row reads 0 rather than its last time until it retires.
	static constexpr std::uint32_t kStoppedEpochs = 16;
	static constexpr std::uint32_t kForgottenEpochs = 256;
	std::array<std::unordered_map<std::string, std::uint32_t>, kSegments> profiledPasses{};
	std::uint32_t timedEpochs = 0;
	std::uint32_t completedFrames = 0;  // callbacks, timed or not: tells "no readback" from "no timestamps"
	std::atomic<double> msPerTick{ 0.0 };  // the last completed epoch's

	// The diagnostic capture's timing (BeginCaptureTiming). captureTiming is read on the host's thread, the rest is the render thread's.
	std::atomic<bool> captureTiming{ false };
	std::uint64_t captureFromRenderFrame = 0;  // epochs submitted after this render frame count toward readiness
	std::vector<bool> captureReadySegments;   // by segment: a timed epoch submitted after the switch has completed
	std::vector<RenderGraphRuntime::CapturedEpoch> capturedEpochs;
	static constexpr std::size_t kMaxCapturedEpochs = 1u << 16;  // between two takes; the rest are dropped

	// One epoch's pass timings. With async epochs the host's thread reads them and hands batches to the render thread
	// through completedInbox, publishing only once the previous batch was taken.
	struct CompletedPass
	{
		std::string name;
		double inclusiveMs = 0.0;
		double exclusiveMs = 0.0;
		double beginMs = 0.0;
	};
	struct CompletedEpoch
	{
		std::size_t segment = kSegments;
		double spanMs = 0.0;
		bool timed = false;
		std::vector<CompletedPass> passes;
		// Passes on the compute queue: their ticks are that queue's, so they stay out of the graphics queue's exclusive times.
		std::vector<CompletedPass> otherQueuePasses;
		// While a capture times epochs: the ranges passes timed inside themselves, and the barrier batches, on the graphics queue.
		std::vector<CompletedPass> subPasses, barriers;
		// While a timestamp trace collects: the frame the epoch ran in, and every range it timed (passes and barrier batches).
		std::uint64_t timestampFrame = 0;
		std::vector<GpuCounters::Timestamps::Range> ranges;
		// The render frame the epoch was submitted in.
		std::uint64_t renderFrame = 0;
	};
	std::vector<CompletedEpoch> hostPending;  // the host's thread only
	std::atomic<std::shared_ptr<std::vector<CompletedEpoch>>> completedInbox;
	// Set after a batch is published to completedInbox: TakeCompletedEpochs, called at every epoch, looks at the inbox (an
	// atomic shared_ptr, which takes a lock) only then.
	std::atomic<bool> completedPublished{ false };

	void Aggregate(CompletedEpoch& a_epoch);

	// Render thread: keeps a_epoch for the diagnostic capture and notes its segment ready (BeginCaptureTiming).
	void Capture(const CompletedEpoch& a_epoch);

	// Render thread: the timings the host's thread has read back since the last call.
	void TakeCompletedEpochs();

	void OnCompletedFrame(std::uint64_t a_frameNumber, const org::runtime::IStatisticsService& a_stats);

	void ReadCompletedEpoch(std::uint64_t a_frameNumber, const org::runtime::IStatisticsService& a_stats, CompletedEpoch& a_out);

	static constexpr double kProfilerMinPassMs = 0.003;

	/** @brief The feature whose client made a pass, from the client id the pass name starts with. Null for the engine's and CS's own. */
	static const char* PassFeature(std::string_view a_pass);

	// "<Feature>::<segment> / <pass>" so the profiler groups passes by feature, and the menu's feature cost chip finds them. An
	// anchor's or stage's pass goes under the feature its client belongs to. These are an epoch's only timings, since a D3D11
	// timer around ExecuteEpoch would also count queue idle time.
	static std::string ProfilerName(Segment a_segment, const std::string& a_pass);

	// Render thread, for the epoch a host frame runs: its segment, and while a timestamp trace collects, the frame it runs in.
	void MarkEpoch(std::uint64_t a_hostFrame, Segment a_segment);

	static void NoCommands(void*, VkCommandBuffer);

	// One segment of an in-stream epoch's execution, for its callback on DXVK's CS thread (which frees it).
	struct StreamSegment
	{
		std::shared_ptr<org::ExternalEpochExecution> execution;
		std::size_t index = 0;
		rhi::Device device;
	};
	static void StreamSegmentCallback(void* a_user, VkCommandBuffer a_commandBuffer);
	// Render thread: opens an epoch's stream state, which the epoch's tickets carry. Returns the one it replaces.
	std::shared_ptr<EpochStream> OpenEpochStream();

	// Render thread: closes the open epoch's stream state and puts a_outer back. Returns the epoch's.
	std::shared_ptr<EpochStream> CloseEpochStream(std::shared_ptr<EpochStream> a_outer);

	// What DXVK's CS thread records in an epoch's place in the stream (EmitEpoch).
	struct DeferredEpoch
	{
		Impl* impl = nullptr;
		std::shared_ptr<org::ExternalEpochExecution> execution;  // null: none
		std::shared_ptr<EpochStream> stream;                       // null: no entry and no exit
		const char* label = "";
		bool execute = true;  // false: the segments are signalled unexecuted
		bool recorded = false;  // the caller records each segment itself (recorder)
		RenderGraphRuntime::SegmentRecorder recorder{};
		rhi::Device device;
	};

	// DXVK's CS thread, in the epoch's place. Waits until the submission thread finished the epoch's tickets, then records:
	// - the entry: everything before it signals streamPoint. When the compute or copy queue waits for that point, DXVK's list ends
	//   here, so that work waits only for what came before the epoch.
	// - each segment, as one external command with its waits and signals; a split segment starts a new list.
	// - the exit: the stream waits for the epoch's compute and copy work, in a new list when the execution's exitSplit says so.
	static void RecordDeferredEpoch(void* a_user, const DxvkOrgInteropStreamRecorder* a_recorder);

	// Render thread, guest mode. Puts an epoch in its place in DXVK's stream. DXVK's CS thread records it there once the
	// submission thread finished the epoch's tickets (RecordDeferredEpoch). a_execute false signals the segments unexecuted.
	// a_recorder records each segment in place of its execution. False when DXVK took nothing.
	bool EmitEpoch(std::shared_ptr<org::ExternalEpochExecution> a_execution, std::shared_ptr<EpochStream> a_stream, bool a_execute,
		const char* a_label, const RenderGraphRuntime::SegmentRecorder* a_recorder = nullptr);

	// Render thread: emits the open external epoch and closes it (EmitExternalEpoch, CloseExternalEpoch).
	bool CloseExternal(bool a_execute, const RenderGraphRuntime::SegmentRecorder* a_recorder);

	// Render thread. Emits an external epoch nobody emitted, its segments unexecuted, before the next epoch.
	void CloseLeftOpenExternal();

	// Queue-level calls on DXVK's device go under DXVK's submission lock. BasicRHI submits through Submit, and the compute queue
	// is only submitted to there (see computeQueue).
	static void LockQueue(void* a_user, VkQueue);

	static void UnlockQueue(void* a_user, VkQueue);

	static void OnStreamSubmitted(void* a_user, VkResult a_result);

	// Blocks until everything handed to DXVK's stream has reached the queue, or the timeout expires.
	bool WaitForStreamSubmissions(std::chrono::milliseconds a_timeout);

	static const char* SegmentLabel(Segment a_segment);

	// Named after the segment's feature so the GPU idle trace sums it under that feature.
	static const char* InputsLabel(Segment a_segment);

	static VkResult Submit(void* a_user, VkQueue a_queue, const VkSubmitInfo2& a_submit);

	static void OnDxvkTeardown(void*, VkDevice);
};

// The caller holds streamOrderMutex. Defined here because the stream order and the epoch emission files both record events.
template <class Wait, class Signal>
void RenderGraphRuntime::Impl::RecordStreamEventLocked(const char* a_kind, const char* a_label, std::uint64_t a_detail, std::span<const Wait> a_waits, std::span<const Signal> a_signals)
{
	auto& event = (*streamEvents)[streamEventCount % kStreamEvents];
	event = {};
	event.serial = streamEventCount++;
	event.kind = a_kind;
	event.label = a_label ? a_label : "";
	event.detail = a_detail;
	std::size_t used = 0;
	for (const auto& wait : a_waits) {
		if (used == event.points.size()) {
			event.truncated = true;
			break;
		}
		event.points[used++] = { wait.semaphore, wait.value };
		++event.waits;
	}
	for (const auto& signal : a_signals) {
		if (used == event.points.size()) {
			event.truncated = true;
			break;
		}
		event.points[used++] = { signal.semaphore, signal.value };
		++event.signals;
	}
}
