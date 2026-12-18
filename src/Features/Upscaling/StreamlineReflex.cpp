// Reflex and PC latency markers: the frame ids the markers share, Reflex's options and its sleep (on the game thread, or on
// native's render thread), and the PCL markers. These pace frames and feed Reflex's and DLSS-G's latency, apart from the
// upscalers and frame generation.

#include "StreamlineInternal.h"

#include "DxvkExports.h"
#include "Features/Upscaling.h"
#include "Snapshot/Publication.h"

#include "../../Globals.h"
#include "../../RenderGraph/Engine/Native/RenderThread.h"
#include "../../RenderGraph/Mode.h"
#include "../../RenderGraph/RenderGraphRuntime.h"
#include "Utils/Switches.h"

#include <chrono>

using namespace StreamlineDetail;

// The frame index the next rendered frame will use. slReflexSleep, SimulationStart, the render-thread
// PCL markers, tags and constants must all agree on one index per frame, or Reflex never sees a frame
// close and its frame limiter falls back to open-loop sleeping.
//
// The simulation frame id of the game update in progress (the snapshot it will publish). Game thread. Each update takes one id,
// and ids only grow: at least the next render frame's id, and above the last update's. With the render thread, two updates can
// publish before one render (the first is never rendered); a shared id gave Reflex two SimulationStart markers for one frame.
// The render frame that first renders the update's snapshot takes this id when no render frame has taken it yet
// (BeginRenderFrame), so the update's simulation markers and its render's markers share one frame.
static uint32_t SimFrameId()
{
	static std::uint64_t s_update = UINT64_MAX;
	static uint32_t s_id = 0;
	const std::uint64_t update = Snapshot::LastGameId() + 1;
	if (update != s_update) {
		s_update = update;
		s_id = (std::max)(g_sl.renderFrameId.load(std::memory_order_acquire) + 1u, s_id + 1u);
		const std::size_t slot = update % g_sl.kSimFrames;
		g_sl.simFrameUpdate[slot].store(0, std::memory_order_release);
		g_sl.simFrameId[slot].store(s_id, std::memory_order_release);
		g_sl.simFrameUpdate[slot].store(update, std::memory_order_release);
	}
	return s_id;
}

namespace StreamlineDetail
{
// The simulation frame id a_update took, or 0 when it took none or a newer update reused its slot. Any thread.
uint32_t SimFrameIdOf(std::uint64_t a_update)
{
	const std::size_t slot = a_update % g_sl.kSimFrames;
	if (g_sl.simFrameUpdate[slot].load(std::memory_order_acquire) != a_update)
		return 0;
	const uint32_t id = g_sl.simFrameId[slot].load(std::memory_order_acquire);
	return g_sl.simFrameUpdate[slot].load(std::memory_order_acquire) == a_update ? id : 0;
}
}  // namespace StreamlineDetail

// CS_REFLEX_REPORT=1: every five seconds, the driver's Reflex frame report for the frames since the last line. It says what Reflex
// measured: the GPU's busy time per frame, the frame period on the GPU, and how long each frame took from simulation start and
// from render submit end to the GPU's end. Any thread that sleeps calls it.
static void LogReflexReport()
{
	static const bool s_report = Switches::On("CS_REFLEX_REPORT");
	if (!s_report || !g_sl.slReflexGetState)
		return;
	static auto s_last = std::chrono::steady_clock::now();
	static uint64_t s_lastFrame = 0;
	const auto now = std::chrono::steady_clock::now();
	if (now - s_last < std::chrono::seconds(5))
		return;
	s_last = now;
	static sl::ReflexState state{};
	if (g_sl.slReflexGetState(state) != sl::Result::eOk || !state.latencyReportAvailable) {
		logger::info("[Reflex] report: not available");
		return;
	}
	uint32_t frames = 0;
	double gpuActive = 0, gpuFrame = 0, simToSubmitEnd = 0, submitEndToGpuEnd = 0, simToGpuEnd = 0, submitToPresent = 0, gpuStartLag = 0;
	uint64_t newest = s_lastFrame;
	for (const auto& r : state.frameReport) {
		if (r.frameID <= s_lastFrame || !r.gpuRenderEndTime || !r.simStartTime || r.gpuFrameTimeUs > 1000000)
			continue;
		++frames;
		newest = (std::max)(newest, r.frameID);
		gpuActive += r.gpuActiveRenderTimeUs;
		gpuFrame += r.gpuFrameTimeUs;
		simToSubmitEnd += static_cast<double>(r.renderSubmitEndTime) - static_cast<double>(r.simStartTime);
		submitEndToGpuEnd += static_cast<double>(r.gpuRenderEndTime) - static_cast<double>(r.renderSubmitEndTime);
		simToGpuEnd += static_cast<double>(r.gpuRenderEndTime) - static_cast<double>(r.simStartTime);
		submitToPresent += static_cast<double>(r.presentStartTime) - static_cast<double>(r.renderSubmitEndTime);
		gpuStartLag += static_cast<double>(r.gpuRenderStartTime) - static_cast<double>(r.renderSubmitStartTime);
	}
	s_lastFrame = newest;
	if (!frames) {
		logger::info("[Reflex] report: no complete frames");
		return;
	}
	const auto ms = [&](double a_us) { return a_us / frames / 1000.0; };
	logger::info("[Reflex] report over {} frames: GPU active {:.2f} ms, GPU frame {:.2f} ms; sim start to submit end {:.2f} ms, submit end to "
				 "present start {:.2f} ms, submit start to GPU start {:.2f} ms, submit end to GPU end {:.2f} ms, sim start to GPU end {:.2f} ms",
		frames, ms(gpuActive), ms(gpuFrame), ms(simToSubmitEnd), ms(submitToPresent), ms(gpuStartLag), ms(submitEndToGpuEnd), ms(simToGpuEnd));
}

void Streamline::UpdateReflex(bool a_enable, bool a_boost, uint32_t a_frameLimitUs)
{
	if (globals::features::upscaling.settings.frameGeneration || g_dlssgCurrentlyLoaded.load(std::memory_order_acquire) ||
		g_fsrfgCurrentlyLoaded.load(std::memory_order_acquire))
		g_sl.frameGenerationHasLoaded.store(true, std::memory_order_relaxed);
	g_sl.latencyMarkersNeeded.store(a_enable || g_sl.frameGenerationHasLoaded.load(std::memory_order_relaxed), std::memory_order_release);
	if (!initialized || !featureReflex)
		return;

	const sl::ReflexMode mode = !a_enable ? sl::ReflexMode::eOff :
	                            a_boost   ? sl::ReflexMode::eLowLatencyWithBoost :
	                                        sl::ReflexMode::eLowLatency;

	if (!g_sl.reflexCacheValid || g_sl.reflexCachedMode != mode || g_sl.reflexCachedFrameLimitUs != a_frameLimitUs) {
		sl::ReflexOptions options{};
		options.mode = mode;
		options.frameLimitUs = a_frameLimitUs;
		const sl::Result reflexRes = g_sl.slReflexSetOptions(options);
		if (reflexRes == sl::Result::eOk) {
			g_sl.reflexCachedMode = mode;
			g_sl.reflexCachedFrameLimitUs = a_frameLimitUs;
			g_sl.reflexCacheValid = true;
			logger::info("[Streamline] Reflex mode={} frameLimitUs={}",
				mode == sl::ReflexMode::eOff ? "off" :
				mode == sl::ReflexMode::eLowLatencyWithBoost ? "low-latency+boost" : "low-latency",
				a_frameLimitUs);
		} else {
			logger::warn("[Streamline] slReflexSetOptions failed (result {})", static_cast<int>(reflexRes));
		}
	}
	// slReflexSleep is where the frame limiter is actually enforced, so it has to run whenever a
	// limit is set -- not only when low-latency mode is on. Gating it on the mode is why the
	// FSR-FG path's cap "could not be applied": frameLimitUs was handed to Reflex and then never
	// given a chance to sleep on it, so the cap fell through to DXVK's limiter, which applies it
	// from the submission thread after the present instead of in the render loop.
	const bool sleeps = mode != sl::ReflexMode::eOff || a_frameLimitUs != 0u;
	g_sl.reflexSleeps.store(sleeps, std::memory_order_release);
	// With native's render thread the render thread sleeps (ReflexSleepRender): the frame limit paces renders, and the game thread
	// never waits for the render side's pacing.
	if (sleeps && !RenderGraph::Engine::Native::RenderThread::Running()) {
		// PollInputDevices can run more than once per rendered frame.
		static uint32_t s_lastSleepFrame = UINT32_MAX;
		const uint32_t simFrame = SimFrameId();
		if (s_lastSleepFrame != simFrame) {
			s_lastSleepFrame = simFrame;
			LogReflexReport();
			if (sl::FrameToken* token = TokenForFrame(simFrame)) {
				ZoneScopedN("CS.Streamline.ReflexSleep");
				const auto start = std::chrono::steady_clock::now();
				g_sl.slReflexSleep(*token);
				RenderGraph::Engine::Native::RenderThread::CountWait(RenderGraph::Engine::Native::RenderThread::Wait::ReflexSleep,
					std::chrono::steady_clock::now() - start);
			}
		}
	}
}

// With native's render thread, each render frame is one Reflex frame from the render thread's view: SimulationStart right after
// Reflex's sleep, SimulationEnd at the render's start (Main_UpdateJitter), then the render and present markers. The game thread
// runs on its own (decoupled at its lane rate, or repeated snapshots), so its updates mark nothing: a game update's start says
// nothing about when a render frame starts.
bool Streamline::RenderThreadSimulationMarkers()
{
	return RenderGraph::Engine::Native::RenderThread::Running();
}

bool Streamline::ReflexSleepsRender() const
{
	return initialized && featureReflex && g_sl.reflexSleeps.load(std::memory_order_acquire);
}

void Streamline::ReflexSleepRender()
{
	if (!initialized)
		return;
	const bool sleeps = featureReflex && g_sl.reflexSleeps.load(std::memory_order_acquire);
	const bool markers = g_sl.slPCLSetMarker && g_sl.latencyMarkersNeeded.load(std::memory_order_acquire) && RenderThreadSimulationMarkers();
	if (!sleeps && !markers)
		return;
	// The render frame about to start: the next id, or the newest update's simulation id when that is ahead (the frame that renders
	// it takes it, BeginRenderFrame).
	const uint32_t id = (std::max)(g_sl.renderFrameId.load(std::memory_order_acquire) + 1u, SimFrameIdOf(Snapshot::LastGameId()));
	sl::FrameToken* token = TokenForFrame(id);
	if (!token)
		return;
	g_sl.sleptRenderFrameId.store(id, std::memory_order_release);
	if (sleeps) {
		LogReflexReport();
		ZoneScopedN("CS.Streamline.ReflexSleep");
		const auto start = std::chrono::steady_clock::now();
		g_sl.slReflexSleep(*token);
		RenderGraph::Engine::Native::RenderThread::CountWait(RenderGraph::Engine::Native::RenderThread::Wait::ReflexSleep,
			std::chrono::steady_clock::now() - start);
	}
	if (markers)
		g_sl.slPCLSetMarker(sl::PCLMarker::eSimulationStart, *token);
}

/**
 * DXVK: a present marker for the render frame a_frameId at its place in the D3D11 stream, after the frame's tags, which DXVK's CS
 * thread records, and before its present. PresentStart tells Streamline which frames' tags to recycle: it walks back from the
 * marker's frame over its 32 slots until one holds another frame. A marker ahead of the frame being tagged, with 32 frames not
 * recycled yet (frame generation turned on after an upscaler ran), matches every slot, and the walk never ends.
 * @return False without DXVK's stream: the caller sets the marker.
 */
static bool QueuePresentMarkerInStream(Streamline::PclMarker a_marker, uint32_t a_frameId)
{
	const auto emit = DxvkExports::Get().emitDeferredExternalCommands;
	if (!emit || !globals::d3d::device)
		return false;
	const auto packed = (static_cast<std::uint64_t>(a_frameId) << 32) | static_cast<std::uint32_t>(a_marker);
	return SUCCEEDED(emit(
		globals::d3d::device,
		[](void* a_packed, const DxvkOrgInteropStreamRecorder*) {
			const auto value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_packed));
			Streamline::GetSingleton()->SetPCLMarkerForFrame(static_cast<Streamline::PclMarker>(static_cast<std::uint32_t>(value)), static_cast<std::uint32_t>(value >> 32));
		},
		reinterpret_cast<void*>(static_cast<std::uintptr_t>(packed))));
}

void Streamline::SetPCLMarker(PclMarker a_marker)
{
	if (!initialized || !g_sl.slPCLSetMarker)
		return;
	if (!g_sl.latencyMarkersNeeded.load(std::memory_order_acquire))
		return;

	// Emit SimulationStart once per game update (the snapshot it will publish), not once per input poll.
	uint32_t simFrame = 0;
	if (a_marker == PclMarker::SimulationStart) {
		// The render thread marks it (ReflexSleepRender).
		if (RenderThreadSimulationMarkers())
			return;
		static std::uint64_t s_lastUpdate = UINT64_MAX;
		const std::uint64_t update = Snapshot::LastGameId() + 1;
		if (s_lastUpdate == update)
			return;
		s_lastUpdate = update;
		simFrame = SimFrameId();
	}

	const bool renderThreadMarker =
		a_marker == PclMarker::RenderSubmitStart || a_marker == PclMarker::RenderSubmitEnd ||
		a_marker == PclMarker::PresentStart || a_marker == PclMarker::PresentEnd ||
		a_marker == PclMarker::TriggerFlash ||
		a_marker == PclMarker::SimulationEnd;
	if ((a_marker == PclMarker::PresentStart || a_marker == PclMarker::PresentEnd) && QueuePresentMarkerInStream(a_marker, MarkerFrameId()))
		return;
	sl::FrameToken* token = renderThreadMarker ?
	                            RenderFrameToken() :
	                            TokenForFrame(simFrame ? simFrame : SimFrameId());
	if (token)
		g_sl.slPCLSetMarker(static_cast<sl::PCLMarker>(a_marker), *token);
}

uint32_t Streamline::MarkerFrameId() const
{
	return g_sl.renderFrameId.load(std::memory_order_acquire);
}

void Streamline::SetPCLMarkerForFrame(PclMarker a_marker, uint32_t a_frameId)
{
	if (!initialized || !g_sl.slPCLSetMarker || !g_sl.latencyMarkersNeeded.load(std::memory_order_acquire))
		return;
	if (sl::FrameToken* token = TokenForFrame(a_frameId))
		g_sl.slPCLSetMarker(static_cast<sl::PCLMarker>(a_marker), *token);
}

// With native's queued present, the present markers come from the submission thread around the swap chain's Present: the render
// thread's presents, and in lockstep every routed update's.
bool Streamline::PresentMarkersOnSubmit()
{
	return (RenderGraph::Engine::Native::RenderThread::Running() || RenderGraph::Mode::Lockstep()) && RenderGraphRuntime::Get().QueuesPresent();
}
