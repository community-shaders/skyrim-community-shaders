#pragma once

// What the RenderGraphRuntime*.cpp files share. Only they include it.

#include "RenderGraphRuntime.h"

#include "Aftermath.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "Globals.h"
#include "Profiler.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/Transients.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "RenderGraph/GpuTimingSource.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageImport.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/NativeInterop.h"
#include "RenderGraph/PipelineCache.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "State.h"
#include "Utils/SharedShaderStore.h"
#include "Utils/Switches.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/PipelineVersions.h"
#include "Utils/Align.h"
#include <ORGModuleServices/BackingPool.h>
#include <ORGModuleServices/PipelineRegistry.h>
#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/Runtime/IUploadService.h>
#include <Render/Runtime/OpenRenderGraphSettings.h>
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
#	include <ORGModuleServices/ShaderCompiler.h>
#endif
#include <Render/RenderGraph/RenderGraphTypes.h>
#include <Render/RenderGraph/RhiExecution.h>
#include <Resources/Mover.h>
#include <Resources/RangePool.h>
#include <Resources/Relocation.h>
#include <Resources/Resource.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <unordered_map>

#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

#include <fmt/ranges.h>

namespace RenderGraph::RuntimeDetail
{
	/** @brief Ends the game: nothing else draws the frame. */
	[[noreturn]] void FaultIsFatal(std::string_view a_what);
}

using RenderGraph::RuntimeDetail::FaultIsFatal;

struct RenderGraphRuntime::Impl
{
	// ReleaseAtFrameEnd's owners, from any thread.
	std::mutex frameEndLock;
	std::vector<std::shared_ptr<const void>> frameEndReleases;
	bool uploadQueueChecked = false;
	/** @brief Fatal on a device without an upload queue of its own, which DCLF needs. Does nothing before the host's first graph. */
	void CheckUploadQueue();
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
	std::unique_ptr<org::services::ShaderCompiler> shaderCompiler;
#endif
	std::vector<std::function<void()>> presentWaits;  // render owner only
	std::shared_ptr<rhi::DevicePtr> device = std::make_shared<rhi::DevicePtr>();
	// The kept recordings' timestamp mode at startup, and whether the profiler has it per pass now (FollowProfilerTimestamps).
	org::RecordingTimestampMode startupTimestampMode = org::RecordingTimestampMode::Off;
	bool timestampModeForced = false;  // by CS_ORG_RECORDING_TIMESTAMPS: the profiler leaves the mode alone
	bool profilerTimestamps = false;
	std::uint32_t profilerIdleFrames = 0;
	// Outlives the host, and goes before the device.
	std::shared_ptr<org::Runtime> graphRuntime;
	std::unique_ptr<org::GraphHost> host;
	// Goes after the host, which commits its moves, and before the runtime it allocates from.
	std::shared_ptr<org::RangePool> geometry;
	// Goes before the host, so that its thread stops and its graphs drop first.
	std::unique_ptr<RenderGraph::BuildManager> builds;
	std::shared_ptr<rhi::TimelinePtr> frameWaitTimeline;
	std::uint64_t copiesBusyLogged = 0;  // segments whose published copies were all busy, logged once each

	std::uint64_t submittedSegments = 0;

	// How many submissions the host had made when each begin frame ended. Its GPU work is done once that many are retired. Overwriting
	// an entry too early would only delay that.
	std::array<std::atomic<std::uint64_t>, 64> endedSubmissions{};
	std::atomic<std::uint64_t> endedFrame{ 0 };
	// Render owner. By frame slot, what the GPU has to finish before a later frame may use the slot.
	std::array<org::GpuPoint, RenderGraph::FrameClock::kSlots> slotPoints;
	std::atomic<std::uint32_t> slotWaits{ 0 };  // since the last report
	std::atomic<std::int64_t> slotWaitNs{ 0 };

	/** @brief Render owner, before the frame clock leaves a_frame. */
	void NoteFrameEnded(std::uint64_t a_frame);

	/** @brief Any thread. Moves the frame clock's gpuCompleted to the newest ended frame whose submissions have all retired. */
	void AdvanceGpuCompleted();

	static const char* SegmentLabel(Segment a_segment);
};
