// Reflex and the PC latency markers: the frame ids they share, Reflex's options and its sleep.

#include "StreamlineInternal.h"

#include "Snapshot/Publication.h"

#include "../../RenderGraph/Mode.h"
#include "../../RenderGraph/Native/RenderThread.h"
#include "../../RenderGraph/RenderGraphRuntime.h"
#include "Utils/Logging.h"
#include "Utils/Switches.h"

#include <chrono>
#include <utility>

using namespace StreamlineDetail;

// The simulation frame id of the game update in progress (the snapshot it will publish). Game thread. slReflexSleep, the PCL markers,
// tags and constants must all agree on one id per frame, or Reflex never sees a frame close and its limiter falls back to
// open-loop sleeping. So the render frame that first renders the update's snapshot takes this id (BeginRenderFrame).
// Ids only grow. Two updates can publish before one render, and Reflex must not get two SimulationStart markers for one id.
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
	// Any thread. A newer update may be reusing the slot, so its owner is checked again after the read.
	uint32_t SimFrameIdOf(std::uint64_t a_update)
	{
		const std::size_t slot = a_update % g_sl.kSimFrames;
		if (g_sl.simFrameUpdate[slot].load(std::memory_order_acquire) != a_update)
			return 0;
		const uint32_t id = g_sl.simFrameId[slot].load(std::memory_order_acquire);
		return g_sl.simFrameUpdate[slot].load(std::memory_order_acquire) == a_update ? id : 0;
	}
}  // namespace StreamlineDetail

// CS_REFLEX_REPORT=1: every five seconds, the driver's Reflex frame report for the frames since the last line. Any thread that sleeps
// calls it.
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
	logger::info(
		"[Reflex] report over {} frames: GPU active {:.2f} ms, GPU frame {:.2f} ms; sim start to submit end {:.2f} ms, submit end to "
		"present start {:.2f} ms, submit start to GPU start {:.2f} ms, submit end to GPU end {:.2f} ms, sim start to GPU end {:.2f} ms",
		frames, ms(gpuActive), ms(gpuFrame), ms(simToSubmitEnd), ms(submitToPresent), ms(gpuStartLag), ms(submitEndToGpuEnd), ms(simToGpuEnd));
}

/** @brief Reflex's sleep for the frame, which also applies the frame limit. */
static void SleepReflex(uint32_t a_frameId)
{
	namespace RenderThread = RenderGraph::Engine::Native::RenderThread;
	LogReflexReport();
	ZoneScopedN("CS.Streamline.ReflexSleep");
	const auto start = std::chrono::steady_clock::now();
	g_sl.slReflexSleep(TokenOf(a_frameId));
	RenderThread::CountWait(RenderThread::Wait::ReflexSleep, std::chrono::steady_clock::now() - start);
}

void Streamline::UpdateReflex(bool a_enable, bool a_boost, bool a_useMarkers, uint32_t a_frameLimitUs)
{
	if (!initialized || !featureReflex)
		return;

	const sl::ReflexMode mode = !a_enable ? sl::ReflexMode::eOff :
	                            a_boost   ? sl::ReflexMode::eLowLatencyWithBoost :
	                                        sl::ReflexMode::eLowLatency;

	// Without the PCL plugin there are no markers to pace from.
	const bool markers = a_enable && a_useMarkers && g_sl.slPCLSetMarker;
	const std::tuple wanted{ mode, a_frameLimitUs, markers };
	if (g_sl.reflexOptions != wanted) {
		sl::ReflexOptions options{};
		options.mode = mode;
		options.frameLimitUs = a_frameLimitUs;
		options.useMarkersToOptimize = markers;
		const sl::Result reflexRes = g_sl.slReflexSetOptions(options);
		if (reflexRes == sl::Result::eOk) {
			g_sl.reflexOptions = wanted;
			logger::info("[Streamline] Reflex mode={} frameLimitUs={} markers={}",
				mode == sl::ReflexMode::eOff                 ? "off" :
				mode == sl::ReflexMode::eLowLatencyWithBoost ? "low-latency+boost" :
															   "low-latency",
				a_frameLimitUs, markers);
		} else {
			// Tried again at each input poll.
			static Util::ReasonLog s_refusals("[Streamline] Reflex refused its options, so it does not pace the frames", spdlog::level::warn);
			s_refusals.Report(fmt::format("slReflexSetOptions failed (result {})", static_cast<int>(reflexRes)));
		}
	}
	// slReflexSleep is where the frame limiter is actually enforced, so it has to run whenever a
	// limit is set, not only when low-latency mode is on. While Reflex refuses the options, its limit is not
	// the one wanted now, so CS's limiter paces instead.
	const bool sleeps = g_sl.reflexOptions == wanted && (mode != sl::ReflexMode::eOff || a_frameLimitUs != 0u);
	g_sl.reflexSleeps.store(sleeps, std::memory_order_release);
	// Native's render thread sleeps itself (ReflexSleepRender), and the game thread never waits for the render side's pacing.
	if (sleeps && !RenderGraph::Engine::Native::RenderThread::Running()) {
		// PollInputDevices can run more than once per rendered frame.
		static uint32_t s_lastSleepFrame = UINT32_MAX;
		const uint32_t simFrame = SimFrameId();
		if (s_lastSleepFrame != simFrame) {
			s_lastSleepFrame = simFrame;
			SleepReflex(simFrame);
		}
	}
}

// With native's render thread, each render frame is one Reflex frame: SimulationStart right after Reflex's sleep, SimulationEnd at the
// render's start (Main_UpdateJitter), then the render and present markers. The game's updates mark nothing: they run at their own
// rate, so an update's start says nothing about when a render frame starts.
bool Streamline::RenderThreadSimulationMarkers()
{
	return RenderGraph::Engine::Native::RenderThread::Running();
}

bool Streamline::ReflexSleepsRender() const
{
	return initialized && featureReflex && g_sl.reflexSleeps.load(std::memory_order_acquire);
}

void Streamline::ReflexSleepRender(bool a_sleeps)
{
	if (!initialized)
		return;
	const bool markers = g_sl.slPCLSetMarker && RenderThreadSimulationMarkers();
	if (!a_sleeps && !markers)
		return;
	// The render frame about to start: the next id, or the newest update's simulation id when that is ahead (the frame that renders
	// it takes it, BeginRenderFrame).
	const uint32_t id = (std::max)(g_sl.renderFrameId.load(std::memory_order_acquire) + 1u, SimFrameIdOf(Snapshot::LastGameId()));
	g_sl.sleptRenderFrameId.store(id, std::memory_order_release);
	if (a_sleeps)
		SleepReflex(id);
	if (markers)
		g_sl.slPCLSetMarker(sl::PCLMarker::eSimulationStart, TokenOf(id));
}

void Streamline::SetPCLMarker(PclMarker a_marker)
{
	if (a_marker != PclMarker::SimulationStart) {
		SetPCLMarkerForFrame(a_marker, MarkerFrameId());
		return;
	}
	// The render thread marks the simulation's start itself (ReflexSleepRender).
	if (!initialized || !g_sl.slPCLSetMarker || RenderThreadSimulationMarkers())
		return;
	// Once per game update (the snapshot it will publish), not once per input poll.
	static std::uint64_t s_lastUpdate = UINT64_MAX;
	const std::uint64_t update = Snapshot::LastGameId() + 1;
	if (std::exchange(s_lastUpdate, update) != update)
		SetPCLMarkerForFrame(a_marker, SimFrameId());
}

uint32_t Streamline::MarkerFrameId() const
{
	return g_sl.renderFrameId.load(std::memory_order_acquire);
}

// In every frame, whatever is switched on. Reflex and DLSS-G pace from the markers, and sl.common recycles the copies it makes of
// frame generation's inputs by them. It goes on making those after the plugin that asked for them is unloaded.
void Streamline::SetPCLMarkerForFrame(PclMarker a_marker, uint32_t a_frameId)
{
	if (!initialized || !g_sl.slPCLSetMarker)
		return;
	g_sl.slPCLSetMarker(static_cast<sl::PCLMarker>(a_marker), TokenOf(a_frameId));
}
