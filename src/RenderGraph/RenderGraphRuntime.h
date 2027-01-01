#pragma once

#include "RenderGraph/Frame/SegmentId.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/Native/Native.h"

#include <chrono>
#include <cstdint>
#include <d3d11.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <winrt/base.h>

struct NativeResourceInfo;
struct NativeTextureWrap;

namespace org::services
{
	class ShaderCompiler;
	class PipelineRegistry;
	class StagedBuilds;
}

namespace rhi
{
	class CommandList;
	class Resource;
	class Timeline;
	struct TimelinePoint;
	template <class TObject>
	class ObjectPtr;
	using TimelinePtr = ObjectPtr<Timeline>;
}

namespace RenderGraph
{
	using BuildManager = org::services::StagedBuilds;
}

namespace org
{
	class GraphHost;
	class RangePool;
	class RenderGraph;
	class Resource;
	class Runtime;
}

/** @brief OpenRenderGraph on BasicRHI's own device. Keep this header free of ORG, BasicRHI and Vulkan includes: they need volk first. */
class RenderGraphRuntime
{
public:
	/** @brief Where in the frame an epoch runs. Each epoch runs every pass, so a pass records work only in its own segment. */
	enum class Segment : std::uint32_t
	{
		// The scene renderer's slots. Features/DrawcallLimitFix/Schedule/Frame.cpp lists the passes of each.
		ZPrepass,     // the main view's depth, after the shadow maps and the depth clear. The first-person depth goes in after it
		MainOpaque,   // the opaque world's G-buffer, after the Prepass clients and the sky
		ShadowView,   // every shadow view's casters, before the main depth
		Forward,      // the blended objects, over the lit world and the water
		FirstPerson,  // the first-person view's colour, after the sun query
		TerrainBake,  // land for Extended Materials' terrain virtual texture, after the main depth, in frames that bake pages
		// The CS stages' epochs, one per RenderGraph::Frame::SegmentId in that order.
		Declared,
		Count = Declared + RenderGraph::Frame::kSegments
	};

	static constexpr Segment StageSegment(std::uint32_t a_segment) { return static_cast<Segment>(static_cast<std::uint32_t>(Segment::Declared) + a_segment); }

	static RenderGraphRuntime& Get();
	/** @brief Start-up: adds the GPU release queues and ORG's and BasicRHI's holders to the holder table (Snapshot/Holders.h). */
	static bool RegisterHolders();

	/** @brief Frames the graph's work may run behind the render thread. Revision-driven epochs publish this many copies. */
	static constexpr std::uint32_t kGameFramesInFlight = RenderGraph::FrameClock::kSlots;

	/** @brief The first capacity of run-indexed services, which can grow. */
	static constexpr std::uint32_t kRunCapacity = 256;

	/** @brief The ORG epoch a segment's passes declare (ExternalPassDesc::Epoch). */
	static constexpr std::uint32_t EpochOf(Segment a_segment) { return static_cast<std::uint32_t>(a_segment); }

	/** @brief At setup, before the first epoch. a_hook runs first inside every epoch's commit. */
	void SetEpochCommitHook(void (*a_hook)(Segment)) { epochCommitHook = a_hook; }

	/** @brief Safe to call repeatedly. A failure stops the game. */
	void Initialize();

	/** @brief Applies CS's settings first, since the runtime reads them when it is made. Throws on failure. */
	static std::shared_ptr<org::Runtime> CreateGraphRuntime(const rhi::DevicePtr& a_device);

	/** @brief False only before setup: a failed start is fatal. */
	bool IsActive() const;

	/** @brief PCI vendor: 0x1002 AMD, 0x10DE NVIDIA, 0x8086 Intel; 0 before Initialize. */
	static std::uint32_t VendorId();

	/** @brief Null when inactive. */
	org::GraphHost* Host();

	/** @brief Render thread: waits for every late recording handed out so far, before another thread drives the host (a park). */
	void JoinLateRecording();

	/** @brief Where the engine's static vertex and index buffers lie. Null while inactive. Any thread. */
	org::RangePool* GeometryPool();

	/** @brief Null before the host exists. Request rebuilds through RenderGraph::Builds instead. */
	RenderGraph::BuildManager* Builds();

	/** @brief Signalled from the upload queue after per-frame copies; null without one. Its signal must be submitted before the present. */
	std::shared_ptr<rhi::TimelinePtr> FrameWaitTimeline() const;
	/** @brief Keeps the BasicRHI device alive for external bindings. */
	std::shared_ptr<const void> DeviceOwner() const;

	/**
	 * @brief Runs one epoch now. Queue the frame's uploads in a_beforePrepare. A failure stops the game. False before setup, or when a
	 * revision-driven epoch ran more often since Present than it has copies.
	 */
	bool ExecuteEpoch(Segment a_segment, const std::function<void(org::RenderGraph&)>& a_beforePrepare = {},
		std::shared_ptr<const void> a_resourceOwner = {});

	/** @brief Render owner, inside the frame's adoption point only. An epoch whose graph failed since the last call is fatal. */
	void PollEpochFailures();

	/** @brief Owner thread, at a frame boundary: attaches finished builds and starts requested ones. Use this, not the host's BuildIfRequested. */
	bool BuildIfRequested(std::string_view a_caller = "build point");

	/** @brief Owner thread. Before the first present, builds every requested graph now; later it is a build point. */
	bool BuildSetupGraphs(std::string_view a_caller);

	/** @brief Render thread, before the present. Serves shader hot reload. */
	void ServiceFrameEnd();
	/** @brief In Renderer::Begin's detour, before Frame::Driver::OnBegin: moves the frame clock on. Any thread that begins a frame. */
	static void OnRendererBegin();
	/**
	 * @brief Render owner, before frame a_frame begins: waits until the GPU has finished the last frame that used its slot. Presents
	 * don't bound the frames in flight: a present may show nothing, and the game or a plugin sets the frame latency. A failed wait is fatal,
	 * which reports a lost device.
	 */
	void WaitFrameSlot(std::uint64_t a_frame);
	/** @brief The slot waits that blocked since the last call. */
	struct SlotWaits
	{
		std::uint32_t count = 0;
		std::int64_t ns = 0;
	};
	SlotWaits TakeSlotWaits();
	/** @brief Render thread, after a successful present. Seals what was submitted so far, which a mid-frame producer may wait for. */
	void SealPresented();
	/** @brief Makes the calling thread the owner of the graph's frame upload instance. */
	void MoveOwnerThread();

	/** @brief Blocks until every epoch handed to the submission thread is on its queue. Call before own queue work that must follow them. */
	void DrainSubmissions(const char* a_why, bool a_anyThread = false);

	/** @brief Whether the caller owns rendering, so its queue work can follow the epochs queued on the submission thread. */
	bool QueuesSubmissions() const;

	/** @brief Render owner. Runs a_closure after the epochs queued so far, or at once before setup. */
	void QueueOnSubmitThread(std::function<void()> a_closure);

	/** @brief Render owner. Runs just before the next present, which can block on GPU work that needs this wait to go first. */
	void WaitBeforePresent(std::function<void()> a_wait);
	/** @brief For the thread that queues or makes the present. */
	std::vector<std::function<void()>> TakePresentWaits();

	/** @brief Render thread: the segments submitted since the last call, a bit each. */
	std::uint64_t TakeSubmittedSegments();

	/** @brief Null without DXC in CS's runtime folder. */
	org::services::ShaderCompiler* ShaderCompiler();

	/** @brief The .hlsl and .hlsli files in it, listed again after a reload that added or removed some. */
	static constexpr const char* kShaderDirectory = "Data/Shaders";
	static const std::vector<std::filesystem::path>& ShaderSourceFiles();

	/** @brief Every live pipeline built from Data/Shaders registers here, for hot reload. Never destroyed: a rebuild may complete at teardown. */
	static org::services::PipelineRegistry* PipelineRegistry();
	/** @brief Any thread. Rebuilds the live pipelines that use a_changedFile, or all, off the render thread (RenderGraph/PipelineVersions.h). */
	static void RequestShaderReload(std::string_view a_changedFile = {}, bool a_force = false);
	/** @brief Any thread. No shader reload is pending or running, and frames bind the newest pipeline versions. */
	static bool DefinesReloadSettled();

	/** @brief Render thread. Holds a_owner until the GPU finishes every submission made so far, on every queue. */
	void ReleaseAfterGpu(std::shared_ptr<const void> a_owner);

	/** @brief Any thread. ReleaseAfterGpu at the frame's end. Freed at once when inactive. */
	void ReleaseAtFrameEnd(std::shared_ptr<const void> a_owner);

	/** @brief The feature that a pass or resource name belongs to ("cs.ssgi.blur"). Null for the engine's and CS's own. Any thread. */
	static const char* FeatureOf(std::string_view a_name);

	/** @brief As in GPU traces ("CS DCLF: main opaque"). Any thread. */
	static std::string SegmentName(Segment a_segment);

	/** @brief For reports. Empty before a device was described. */
	struct DeviceDescription
	{
		std::string backend;  // "vulkan (native)", "d3d12 (native)"; empty without the graph
		std::string name;
		std::uint32_t vendorId = 0, deviceId = 0;
		std::uint64_t driverVersion = 0;  // Vulkan's 32 bits, or D3D12's four 16-bit parts
		std::string driver;               // decoded
		std::uint32_t apiVersion = 0;
		float timestampPeriodNs = 0.0f;  // 0 on D3D12
		std::uint64_t dedicatedVideoMemory = 0;
	};
	/** @brief Any thread. */
	static DeviceDescription Describe();

	/** @brief The graphics queue's timestamp period, 0 without a graph. Any thread. */
	double GpuMillisecondsPerTick() const;

	~RenderGraphRuntime();

private:
	RenderGraphRuntime() = default;
	/** @brief Render thread, every frame: serves the reload, raises ShaderGeneration for new versions and releases unpinned ones. */
	void ServicePipelineReload();
	/** @brief Render owner, at Renderer::Begin. */
	void NoteFrameBegin();
	[[noreturn]] void OnEpochFailed(std::uint32_t a_epoch, const std::string& a_error);
	/** @brief A throw is fatal. */
	bool GuardedBuild(const std::function<bool()>& a_build);

	struct Impl;
	/** @brief Initialize's steps, in this order. Activate moves the Impl being built into impl. */
	void DescribeDevice(std::unique_ptr<Impl>& state);
	void MakeGraphHost(std::unique_ptr<Impl>& state);
	void InstallHostCallbacks(std::unique_ptr<Impl>& state);
	void ConfigureAsyncEpochs(std::unique_ptr<Impl>& state);
	void MakeBuildManager(std::unique_ptr<Impl>& state);
	void Activate(std::unique_ptr<Impl>& state);
	/** @brief Only with ORG_MODULE_SERVICES_HAS_DXC. */
	void StartShaderCompiler();

	std::unique_ptr<Impl> impl;
	void (*epochCommitHook)(Segment) = nullptr;
	std::uint64_t pipelineGenerationPublished = 0;  // the newest generation the registry's Service published
	std::uint64_t pipelineGenerationRaised = 0;     // the last ShaderGeneration written
	double reloadProgressLoggedAt = 0.0;            // the running reload's age then
	std::uint64_t definesRevisionSeen = 0;          // State's, at the last ServicePipelineReload
};
