// RenderGraphRuntime's setup and its state accessors.

#include <OpenRenderGraph/Host/EpochBuilds.h>
#include <OpenRenderGraph/Host/HostFramePlacement.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <OpenRenderGraph/Switches.h>
#include <Render/Capture/CommandLog.h>
#include <Render/RenderGraph/LateRecording.h>
#include <Render/Runtime/WaitOrder.h>
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include <rhi_memcheck.h>

#include "RenderGraph/DeviceFeatures.h"
#include "RenderGraph/Frame/SizeHistory.h"
#include "RenderGraph/GraphSwitches.h"
#include "RenderGraph/MemoryWait.h"
#include "RenderGraphRuntimeInternal.h"
#include "Utils/CompiledShaders.h"
#include "Utils/FileSystem.h"

namespace
{
	// Shader compiles read it on any thread.
	std::atomic<std::uint32_t> describedVendorId{ 0 };

	std::mutex describedDeviceMutex;
	RenderGraphRuntime::DeviceDescription describedDevice;

	void SetDescribedDevice(RenderGraphRuntime::DeviceDescription a_description)
	{
		std::lock_guard lock(describedDeviceMutex);
		describedDevice = std::move(a_description);
	}

	std::string DriverText(const AdapterFeatureInfo& a_adapter)
	{
		const auto driver = a_adapter.driverVersion;
		if (RenderGraph::Backend::IsD3D12())
			return fmt::format("{}.{}.{}.{}", driver >> 48, (driver >> 32) & 0xFFFF, (driver >> 16) & 0xFFFF, driver & 0xFFFF);
		// As the vendor packs it on Windows: NVIDIA 10.8.8.6, Intel 18.14, the others as Vulkan does.
		return a_adapter.vendorId == 0x10DE ? fmt::format("{}.{:02}", driver >> 22, (driver >> 14) & 0xFF) :
		       a_adapter.vendorId == 0x8086 ? fmt::format("{}.{}", driver >> 14, driver & 0x3FFF) :
		                                      fmt::format("{}.{}.{}", VK_API_VERSION_MAJOR(driver), VK_API_VERSION_MINOR(driver), VK_API_VERSION_PATCH(driver));
	}
}

std::uint32_t RenderGraphRuntime::VendorId()
{
	return describedVendorId.load(std::memory_order_relaxed);
}

RenderGraphRuntime::DeviceDescription RenderGraphRuntime::Describe()
{
	std::lock_guard lock(describedDeviceMutex);
	return describedDevice;
}

namespace RenderGraph::RuntimeDetail
{
	void FaultIsFatal(std::string_view a_what)
	{
		RenderGraph::Fatal("the render graph",
			fmt::format("{}. Nothing else can draw the game, so it stops. Send CommunityShaders.log to the developers.", a_what));
	}
}

RenderGraphRuntime& RenderGraphRuntime::Get()
{
	static RenderGraphRuntime s_runtime;
	return s_runtime;
}

std::shared_ptr<org::Runtime> RenderGraphRuntime::CreateGraphRuntime(const rhi::DevicePtr& a_device)
{
	RenderGraph::InstallGraphSwitches();
	// CS_ORG_ALIAS_LOG=1 logs every alias plan's placements, ranks and exclusions.
	if (Switches::Equals("CS_ORG_ALIAS_LOG", "1")) {
		auto settings = org::runtime::GetOpenRenderGraphSettings();
		settings.autoAliasEnableLogging = true;
		org::runtime::SetOpenRenderGraphSettings(settings);
	}
	// On in every build: the performance overlay's pass graph needs the timestamps, and the kept recordings write none while the profiler is
	// idle (FollowProfilerTimestamps). The runtime below takes the setting when it makes the statistics.
	const bool passStatistics = !Switches::Off("CS_ORG_PASS_STATISTICS");
	if (!passStatistics) {
		auto settings = org::runtime::GetOpenRenderGraphSettings();
		settings.collectPassStatistics = false;
		settings.collectPipelineStatistics = false;
		org::runtime::SetOpenRenderGraphSettings(settings);
		logger::info("[ORG] no pass timestamps (CS_ORG_PASS_STATISTICS=0)");
	}
	if (globals::profiler)
		globals::profiler->SetGraphGpuTimes(passStatistics);
	// kRunCapacity is only where the runs start. An error deep in ORG's services, such as an unmapped staging page, is fatal.
	return org::Runtime::Create({ .device = a_device.Get(),
		.backend = RenderGraph::Backend::Active(),
		.slots = kRunCapacity,
		.tasks = RenderGraph::Frame::GraphTaskService(),
		.onError = RenderGraph::FatalHandler("ORG runtime") });
}

namespace
{
	[[noreturn]] void CouldNotStart(std::string_view a_reason)
	{
		FaultIsFatal(fmt::format("it could not start ({})", a_reason));
	}
}

void RenderGraphRuntime::Initialize()
{
	if (impl)
		return;
	// Before any program loads.
	RenderGraph::Programs::InstallEnvironment();
	org::capture::SetLogging(true);
	org::capture::SetStampSource([]() noexcept {
		const auto render = RenderGraph::Frame::SizeHistory::Render(), display = RenderGraph::Frame::SizeHistory::Display();
		return org::capture::Stamp{ globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0, render.width, render.height, display.width, display.height };
	});

	auto state = std::make_unique<Impl>();
	DescribeDevice(state);
	MakeGraphHost(state);
	InstallHostCallbacks(state);
	ConfigureAsyncEpochs(state);
	MakeBuildManager(state);
	Activate(state);
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
	StartShaderCompiler();
#endif
	IndirectCommandsFeatureInfo indirect{};
	if ((*impl->device)->QueryFeatureInfo(&indirect.header) == rhi::Result::Ok) {
		logger::info("[ORG] Indirect commands: generated commands {}, index buffer arguments {}, pipeline sets {} (up to {} pipelines)",
			indirect.constantArguments, indirect.indexBufferArguments, indirect.pipelineSets, indirect.maxPipelineSetCount);
	}
}

void RenderGraphRuntime::DescribeDevice(std::unique_ptr<Impl>& state)
{
	state->device = RenderGraph::Engine::Native::Device();
	if (!state->device || !*state->device)
		CouldNotStart("there is no BasicRHI device");
	const bool d3d12 = RenderGraph::Backend::IsD3D12();
	AdapterFeatureInfo adapter{};
	if ((*state->device)->QueryFeatureInfo(&adapter.header) == rhi::Result::Ok) {
		// The shaders' workarounds need the vendor (CS_GPU_AMD).
		describedVendorId.store(adapter.vendorId, std::memory_order_relaxed);
		SetDescribedDevice({ .backend = d3d12 ? "d3d12 (native)" : "vulkan (native)",
			.name = adapter.name,
			.vendorId = adapter.vendorId,
			.deviceId = adapter.deviceId,
			.driverVersion = adapter.driverVersion,
			.driver = DriverText(adapter),
			.apiVersion = adapter.apiVersion,
			.timestampPeriodNs = adapter.timestampPeriodNs,
			.dedicatedVideoMemory = adapter.dedicatedVideoMemory });
		logger::info("[RenderGraph] {} device: {} (vendor {:#06x}, device {:#06x}){}", d3d12 ? "D3D12" : "Vulkan", adapter.name, adapter.vendorId, adapter.deviceId,
			d3d12 ? std::string() : fmt::format(", Vulkan {}.{}.{}", VK_API_VERSION_MAJOR(adapter.apiVersion), VK_API_VERSION_MINOR(adapter.apiVersion), VK_API_VERSION_PATCH(adapter.apiVersion)));
	}
	RenderGraph::Engine::Native::Stage("render graph", "the graph host runs natively on BasicRHI's device (epochs submit directly)");
}

void RenderGraphRuntime::MakeGraphHost(std::unique_ptr<Impl>& state)
{
	try {
		// Few passes gain from the compute queue, and on AMD the extra submissions and waits cost more than that.
		{
			const bool asyncCompute = Switches::On("CS_ORG_ASYNC_COMPUTE") || (VendorId() != 0x1002 && !Switches::Off("CS_ORG_ASYNC_COMPUTE"));
			auto settings = org::runtime::GetOpenRenderGraphSettings();
			settings.useAsyncCompute = asyncCompute;
			settings.passShuffleSeed = std::strtoull(Switches::Value("CS_ORG_SHUFFLE_PASSES").c_str(), nullptr, 10);
			settings.passOrder = org::runtime::PassOrder::ByLevel;
			// Memcheck's content checks look between passes.
			if (const auto* memcheck = rhi::memcheck::Active(); memcheck && memcheck->serial) {
				settings.useAsyncCompute = false;
				settings.onePassPerBatch = true;
				logger::info("[ORG] memcheck: one pass per batch, no async compute");
			}
			org::runtime::SetOpenRenderGraphSettings(settings);
			logger::info("[ORG] passes for the compute queue run on the {} queue", settings.useAsyncCompute ? "compute" : "graphics");
			logger::info("[ORG] passes run by level");
			if (settings.passShuffleSeed)
				logger::info("[ORG] passes that nothing orders are shuffled by seed {}", settings.passShuffleSeed);
		}
		org::HostDesc desc{};
		// Nothing outside the graph shares its queues.
		desc.queueBoundary = { .entry = false, .exit = false };
		desc.framesInFlight = kGameFramesInFlight;
		// The ledgers carry each image's layout between executions.
		desc.externalHomeStates = false;
		// Revision-driven epochs submit their recordings again.
		desc.reuseRecordings = true;
		// The commit stays on the render thread.
		desc.submissionThread = true;
		logger::info("[ORG] epochs are finished on a submission thread");
		desc.mergeTicketSubmissions = true;
		// The group stays open while the GPU has enough queued: fewer, longer submissions.
		desc.holdTicketSubmissions = true;
		// The seal goes after the frame's epochs on the submission thread, and so does the present.
		desc.queuedSeals = true;
		// Every graph queue waits for the relocation batch, and the batch for every queue, before moves are adopted.
		desc.relocationFence = true;
		desc.queuedRelocations = true;
		// Uploads are recorded on the queue that uses them first, so a pass must declare every upload it reads. An undeclared read can hang the GPU.
		desc.queueScopedUploads = true;
		// Only the frame values' scatter waits for their CPU signal (FrameValues::FrameWaitBuffer). Their readers follow it by its buffers.
		desc.scopedFrameWait = true;
		// The build manager rebuilds these off the render thread.
		desc.reportStaleAliasPlacements = true;
		desc.epochOrder = FrameAnchors::EpochOrder();
		logger::info("[ORG] epoch order: {}", fmt::format("{}", fmt::join(desc.epochOrder, ",")));
		state->graphRuntime = RenderGraph::Engine::Native::TakeGraphRuntime();
		if (!state->graphRuntime)
			CouldNotStart("no ORG runtime was made with the device");
		desc.runtime = state->graphRuntime;
		RenderGraph::InstallMemoryGate();
		state->host = std::make_unique<org::GraphHost>(std::move(desc));
		// The build manager builds off the render thread. An epoch with no graph is still built at its first submission.
		state->host->SetExplicitBuilds(true);
		// The host packs every epoch's transients over the whole frame (ORG_FRAME_PLACEMENT, 0 turns it off).
		{
			auto placement = org::FramePlacementSettings::FromSwitches(true);
			// Fragment epochs (DCLF's) can run more than once a frame, and a resource that crosses their runs must span the whole epoch.
			for (const auto& entry : RenderGraph::Frame::Recipes::PositionedEpochs())
				if (entry.owner != RenderGraph::Frame::Recipes::Owner::Cs)
					placement.repeatedEpochs.push_back(entry.epoch);
			state->host->SetFramePlacement(std::move(placement));
		}
		// The engine's static vertex and index buffers.
		state->geometry = org::RangePool::Create({ .name = "Engine::Geometry" });
		// A write to a sealed (Static) resource.
		org::relocation::SetSealedWriteHandler([](std::string_view a_message) {
			logger::error("[ORG] {}", a_message);
			if (RenderGraph::Frame::Driver::MismatchFatal())
				RenderGraph::Fatal("sealed write", fmt::format("{}. Development builds stop here (CS_ORG_MISMATCH_FATAL=0 logs it instead).", a_message));
		});
		// A thread that waits for a later stage of the frame while it holds the sequencer can close a circle.
		org::runtime::SetWaitOrderViolation([](std::string_view a_message) {
			logger::error("[ORG] wait order: {}", a_message);
			if (RenderGraph::Frame::Driver::MismatchFatal())
				RenderGraph::Fatal("wait order", fmt::format("{}. Development builds stop here (CS_ORG_MISMATCH_FATAL=0 logs it instead).", a_message));
		});
		// Before any build, since packets bind it. DCLF's frame values need it.
		auto timeline = std::make_shared<rhi::TimelinePtr>();
		if ((*state->device)->CreateTimeline(*timeline, 0, "CS frame values") != rhi::Result::Ok || !*timeline)
			CouldNotStart("the frame-wait timeline could not be created");
		state->frameWaitTimeline = timeline;
		state->host->SetFrameWaitTimeline(std::move(timeline));
	} catch (const std::exception& e) {
		CouldNotStart(std::string("graph host creation failed: ") + e.what());
	}
}

void RenderGraphRuntime::InstallHostCallbacks(std::unique_ptr<Impl>& state)
{
	// Native stages are all kept recordings, which report no GPU timings without this.
	if (Switches::Equals("CS_ORG_RECORDING_TIMESTAMPS", "1") || Switches::EqualsNoCase("CS_ORG_RECORDING_TIMESTAMPS", "passes"))
		state->startupTimestampMode = org::RecordingTimestampMode::Passes;
	else if (Switches::EqualsNoCase("CS_ORG_RECORDING_TIMESTAMPS", "lists") ||
			 (!Switches::Equals("CS_ORG_RECORDING_TIMESTAMPS", "0") && GpuTimingSource::Collecting()))
		state->startupTimestampMode = org::RecordingTimestampMode::Lists;
	state->timestampModeForced = Switches::IsSet("CS_ORG_RECORDING_TIMESTAMPS");
	state->host->SetRecordingTimestampMode(state->startupTimestampMode);
	// FollowProfilerTimestamps keeps the shared pools in step later.
	if (state->graphRuntime)
		if (const auto& statistics = state->graphRuntime->Statistics())
			statistics->SetSharedTimestamps(state->startupTimestampMode != org::RecordingTimestampMode::Off);
	state->host->SetCompletedFrameCallback(&GpuTimingSource::OnCompletedFrame);
	// On the host's thread with async epochs.
	state->host->SetRetiredCallback([self = state.get()](std::uint64_t a_submissions) {
		RenderGraph::Frame::Retirement::NoteGraphSubmissionsRetired(a_submissions);
		self->AdvanceGpuCompleted();
	});
	state->host->SetEpochFailedCallback([this](const org::EpochFailure& a_failure) {
		OnEpochFailed(a_failure.epoch, a_failure.error);
	});
	// Builds pin the pipeline versions their recordings bind. A shader reload changes them only with the revision that adopts rebuilt graphs.
	RenderGraph::PipelineVersions::Attach(*state->host);
	RenderGraph::PipelineVersions::Install();
	// Before any graph is built, so the extension rebuilds nothing.
	FrameAnchors::Attach(*state->host);
}

void RenderGraphRuntime::ConfigureAsyncEpochs(std::unique_ptr<Impl>& state)
{
	try {
		const auto segments = FrameAnchors::SegmentEpochs();
		// Each stage submission writes its staging run whole (FrameAnchors' commit), so the host skips its clear.
		state->host->SetStagedEpochs(segments);
		// Each stage has a range of its own in the frame arena, so alias plans repeat every frame. In a shared arena another epoch would
		// take the memory between frames, and every admission would plan again.
		RenderGraph::Frame::Transients::Install(*state->host);
		logger::info("[ORG] frame segments: epochs {} are revision-driven and open", fmt::format("{}", fmt::join(segments, ",")));
		state->host->SetInlineAtExecution(true);
		logger::info(
			"[ORG] every epoch submits directly, and passes recorded at execution are recorded "
			"inline into their epoch's command list");
		// Late recording shares the frame-critical lanes with DCLF's culls and sorts, so it leaves one free where it can. Two workers keep a
		// frame's jobs from queueing behind one another.
		const std::uint32_t frameLanes = RenderGraph::Frame::SharedExecutor().FrameJobs();
		const std::uint32_t workers = std::clamp<std::uint32_t>(frameLanes > 1 ? frameLanes - 1 : 1u, 1u, 2u);
		state->host->SetLateRecordingConcurrency(workers);
		state->host->SetLateRecording(org::GraphHost::LateRecording::Worker);
		// A batch recorded on the render thread or at its submission is a defect.
		const bool strict = RenderGraph::Frame::Driver::MismatchFatal() && !Switches::Off("CS_ORG_LATE_RECORD_STRICT");
		org::SetLateRecordingStrict(strict ? +[](std::string_view a_what) { RenderGraph::Fatal("late recording", a_what); } : nullptr);
		logger::info("[ORG] late batches are recorded on {} late recording worker(s){}", workers,
			strict ? "; a batch recorded elsewhere is fatal (CS_ORG_LATE_RECORD_STRICT)" : "");
		// Every epoch is revision-driven: it submits its revision's recording and needs no live ticket.
		const auto epochOrder = FrameAnchors::EpochOrder();
		state->host->SetAsyncEpochs(epochOrder, epochOrder);
		logger::info("[ORG] Async epochs: each epoch is prepared and recorded ahead on the graph host's thread; the render thread submits (the fragment sources' from their fragments)");
	} catch (const std::exception& e) {
		CouldNotStart(std::string("async epochs unavailable: ") + e.what());
	}
}

void RenderGraphRuntime::MakeBuildManager(std::unique_ptr<Impl>& state)
{
	// The fragment sources' builds attach with the fragment recorded on them (Frame::Revision::RegisterFragmentSource).
	RenderGraph::BuildManager::Desc builds{};
	builds.host = state->host.get();
	for (const auto fragmentSegment : RenderGraph::Frame::Revision::FragmentSegments())
		if (fragmentSegment < static_cast<std::uint32_t>(Segment::Count)) {
			const auto epoch = EpochOf(static_cast<Segment>(fragmentSegment));
			if (std::ranges::find(builds.laneOnly, epoch) == builds.laneOnly.end())
				builds.laneOnly.push_back(epoch);
		}
	builds.label = [](std::uint32_t a_epoch) -> std::string {
		return a_epoch < static_cast<std::uint32_t>(Segment::Count) ? std::string(Impl::SegmentLabel(static_cast<Segment>(a_epoch))) :
		                                                              fmt::format("epoch {}", a_epoch);
	};
	// The frame anchors report their own, with the clients in them.
	builds.onFailed = [this](std::uint32_t a_epoch, bool, const std::string& a_error) {
		if (!FrameAnchors::NamesOf(a_epoch))
			OnEpochFailed(a_epoch, a_error);
	};
	state->builds = RenderGraph::MakeBuildManager(std::move(builds));
}

void RenderGraphRuntime::Activate(std::unique_ptr<Impl>& state)
{
	impl = std::move(state);
	impl->CheckUploadQueue();
	logger::info("[ORG] Render graph runs natively on BasicRHI's {} device; submissions go to its queues directly",
		RenderGraph::Backend::Name(RenderGraph::Backend::Active()));
	// Nsight Perf's Vulkan backend: frame boundaries under the native queue lock, the graph's passes as ranges.
	if (NativeVulkanDeviceInfo nativeDevice{}; RenderGraph::Engine::Native::DescribeVulkanDevice(nativeDevice))
		GpuCounters::RegisterVulkanDevice(nativeDevice, *impl->host);
	else
		logger::info("[GpuCounters] D3D12: no hardware counters (the Vulkan backend records into Vulkan command buffers)");
}

#if defined(ORG_MODULE_SERVICES_HAS_DXC)
void RenderGraphRuntime::StartShaderCompiler()
{
	// From CS's runtime folder, since another dxcompiler.dll without SPIR-V may already be loaded.
	const std::filesystem::path compilerDirectory = Util::PathHelpers::GetRuntimeDir();
	impl->shaderCompiler = std::make_unique<org::services::ShaderCompiler>(std::filesystem::path{}, compilerDirectory, Util::SharedShaderStore());
	// DCLF points it at its build pump once it compiles stages.
	impl->shaderCompiler->Configure([](org::services::ServiceTask a_task) {
		return RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Background, "ORG shader compile", std::move(a_task));
	});
	if (auto inspector = Util::CompiledShaders::Inspect({}))
		impl->shaderCompiler->Inspect(std::move(inspector));
	// Files may have changed after a reload. This also runs after a publish, which changes none.
	PipelineRegistry()->AddListener([sourcesGeneration = PipelineRegistry()->SourcesGeneration()]() mutable {
		const auto current = PipelineRegistry()->SourcesGeneration();
		if (current == sourcesGeneration)
			return;
		sourcesGeneration = current;
		Util::BeginShaderStoreGeneration();
	});
	if (!impl->shaderCompiler->Available())
		CouldNotStart(fmt::format("dxcompiler.dll could not be loaded from {}", compilerDirectory.string()));
}
#endif

RenderGraphRuntime::~RenderGraphRuntime()
{
	// At process exit the driver may already be gone, so no Vulkan call is safe: the graph state is leaked.
	(void)impl.release();
}

bool RenderGraphRuntime::IsActive() const
{
	return impl != nullptr;
}

org::GraphHost* RenderGraphRuntime::Host()
{
	return impl ? impl->host.get() : nullptr;
}

void RenderGraphRuntime::JoinLateRecording()
{
	if (auto* host = Host())
		host->JoinLateRecording();
}

org::RangePool* RenderGraphRuntime::GeometryPool()
{
	return impl ? impl->geometry.get() : nullptr;
}

RenderGraph::BuildManager* RenderGraphRuntime::Builds()
{
	return impl ? impl->builds.get() : nullptr;
}
