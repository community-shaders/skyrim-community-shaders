// Frame generation (DLSS-G and FSR-FG): the plugins' load changes at swap chain teardown, their options and present-time state,
// and the per-frame inputs: the UI stage's pass in graph modes, the interop ring in plain D3D11 mode, and passthrough tags when
// a frame has none.

#include "StreamlineInternal.h"

#include "../../RenderGraph/Backend.h"
#include "../../RenderGraph/Engine/Native/Native.h"
#include "ORGUpscaling.h"

#include <array>
#include <chrono>
#include <mutex>
#include <span>

using namespace StreamlineDetail;

namespace
{
	bool ReconcileFgFeatureLoad(sl::Feature a_feature, std::atomic<bool>& a_desired, std::atomic<bool>& a_current)
	{
		const bool want = a_desired.load(std::memory_order_acquire);
		if (want == a_current.load(std::memory_order_acquire))
			return true;
		if (!g_sl.slSetFeatureLoaded)
			return false;
		if (g_sl.slSetFeatureLoaded(a_feature, want) != sl::Result::eOk)
			return false;
		a_current.store(want, std::memory_order_release);
		if (a_feature == sl::kFeatureFSR_G && !want)
			g_fsrfgOwnsPresent.store(false, std::memory_order_release);
		if (want) {
			// Safe: render thread is blocked on the present lock during swapchain teardown/recreation.
			if (a_feature == sl::kFeatureDLSS_G) {
				g_sl.slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", reinterpret_cast<void*&>(g_sl.slDLSSGSetOptions));
				g_sl.slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", reinterpret_cast<void*&>(g_sl.slDLSSGGetState));
				// The options and state calls are made unchecked from here on.
				if (!g_sl.slDLSSGSetOptions || !g_sl.slDLSSGGetState)
					return false;
			} else if (a_feature == sl::kFeatureFSR_G) {
				g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationSetOptions", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationSetOptions));
				g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRGetFrameGenState", reinterpret_cast<void*&>(g_sl.slFSRGetFrameGenState));
				g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationDiscardPreparedFrame", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationDiscardPreparedFrame));
				g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationOwnsSwapchain", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationOwnsSwapchain));
				g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationCompleteSwapchainTeardown", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationCompleteSwapchainTeardown));
			}
		}
		return true;
	}

	// Runs between the swap chain's destruction and creation.
	bool SwapchainTornDown()
	{
		// Per-swapchain options are invalid after teardown.
		g_sl.dlssgModeCached = false;
		g_sl.dlssgModeOn = false;

		g_sl.dlssgCloneTagsPrimed.store(false, std::memory_order_release);

		if (g_fsrfgCurrentlyLoaded.load(std::memory_order_acquire)) {
			if (g_sl.slFSRFrameGenerationCompleteSwapchainTeardown) {
				bool teardownComplete = false;
				const bool releaseFeatureContext = !g_fsrfgDesiredLoaded.load(std::memory_order_acquire);
				teardownComplete = g_sl.slFSRFrameGenerationCompleteSwapchainTeardown(releaseFeatureContext);
				if (!teardownComplete)
					return false;
			} else {
				g_fsrfgCurrentlyLoaded.store(false, std::memory_order_release);
			}
		}

		const bool dlssgReconciled = ReconcileFgFeatureLoad(
			sl::kFeatureDLSS_G, g_dlssgDesiredLoaded, g_dlssgCurrentlyLoaded);
		const bool fsrfgReconciled = ReconcileFgFeatureLoad(
			sl::kFeatureFSR_G, g_fsrfgDesiredLoaded, g_fsrfgCurrentlyLoaded);
		return dlssgReconciled && fsrfgReconciled;
	}
}

bool Streamline::DiscardFSRFrameGenerationPreparedFrame()
{
	if (!g_fsrfgCurrentlyLoaded.load(std::memory_order_acquire))
		return true;
	if (!g_sl.slFSRFrameGenerationDiscardPreparedFrame)
		return false;

	const sl::ViewportHandle fgViewport{ 1 };
	const sl::Result result = cs_DiscardFSRFrameGenerationPreparedFrame(fgViewport);
	if (result == sl::Result::eErrorInvalidState) {
		return true;
	}
	if (result != sl::Result::eOk) {
		logger::error("[Streamline] FSR prepared-frame discard failed (result {})",
			static_cast<int>(result));
		return false;
	}


	return true;
}

void Streamline::CaptureDLSSGPresentState()
{
	if (!initialized || !featureDLSSG ||
		!g_dlssgCurrentlyLoaded.load(std::memory_order_acquire) || !g_sl.dlssgModeOn)
		return;
	sl::DLSSGState state{};
	const auto queryStart = std::chrono::steady_clock::now();
	const sl::Result queried = g_sl.slDLSSGGetState(g_sl.viewport, state, nullptr);
	{
		// The query's wall time, logged with the sampled state below: Streamline synchronises it with the present thread.
		static double s_queryMs = 0.0, s_queryMaxMs = 0.0;
		static uint32_t s_queries = 0;
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - queryStart).count();
		s_queryMs += ms;
		s_queryMaxMs = (std::max)(s_queryMaxMs, ms);
		if (++s_queries == 600u) {
			logger::info("[Streamline] DLSS-G state query: {:.3f} ms a frame (at most {:.2f}) over {} frames", s_queryMs / s_queries, s_queryMaxMs, s_queries);
			s_queryMs = s_queryMaxMs = 0.0;
			s_queries = 0;
		}
	}
	if (queried == sl::Result::eOk) {
		// state.status says why DLSS-G is not generating. Report each distinct value once:
		// without it a non-functional DLSS-G is silent and simply halves the frame rate.
		static uint32_t s_dlssgLastPresented = UINT32_MAX;
		if (s_dlssgLastPresented != state.numFramesActuallyPresented) {
			const uint32_t prev = s_dlssgLastPresented;
			s_dlssgLastPresented = state.numFramesActuallyPresented;
			if (prev != UINT32_MAX && state.numFramesActuallyPresented < 2u)
				logger::warn("[Streamline] DLSS-G stopped generating: presenting {} (was {})",
					state.numFramesActuallyPresented, prev);
		}
		g_sl.dlssgVsyncSupported.store(state.bIsVsyncSupportAvailable == sl::Boolean::eTrue,
			std::memory_order_release);
		static uint32_t s_sampleTick = 0u;
		if ((++s_sampleTick % 600u) == 0u) {
			logger::info("[Streamline] DLSS-G presented {} frame(s) since last query (status 0x{:X}, max {}, vsyncSupportAvailable={})",
				state.numFramesActuallyPresented, static_cast<uint32_t>(state.status), state.numFramesToGenerateMax,
				state.bIsVsyncSupportAvailable == sl::Boolean::eTrue ? "yes" :
				state.bIsVsyncSupportAvailable == sl::Boolean::eFalse ? "no" : "invalid");
		}
		static uint32_t s_lastStatus = UINT32_MAX;
		const uint32_t status = static_cast<uint32_t>(state.status);
		if (status != s_lastStatus) {
			s_lastStatus = status;
			if (status == 0u) {
				logger::info("[Streamline] DLSS-G status OK (presenting {} frames, max {})",
					state.numFramesActuallyPresented, state.numFramesToGenerateMax);
			} else {
				logger::warn("[Streamline] DLSS-G NOT generating - status 0x{:X}{}{}{}{}{} (presenting {})",
					status,
					(status & 0x1) ? " resolutionTooLow" : "",
					(status & 0x2) ? " reflexNotDetectedAtRuntime" : "",
					(status & 0x4) ? " hdrFormatNotSupported" : "",
					(status & 0x8) ? " commonConstantsInvalid" : "",
					(status & 0x10) ? " getCurrentBackBufferIndexNotCalled" : "",
					state.numFramesActuallyPresented);
			}
		}
		g_sl.frameGenerationMultiplier.store(
			std::max(state.numFramesActuallyPresented, 1u), std::memory_order_release);
		g_sl.dlssgCloneTagsPrimed.store(true, std::memory_order_release);
	}
}

/**
 * @brief FSR-FG's inputs as the UI stage's pass, after the hudless copy (ORGUpscaling::QueueFrameGenInputs): the frame's constants
 * now, then the tags and the prepare on the pass's own command list when it records. The images are kMAIN's depth (or its copy),
 * the motion vectors and the hudless, each in the state its info names: for the hudless, the one the present finds it in. Everything the
 * recording uses is captured by value, so a replayed recording records the same prepare again.
 */
static sl::Result cs_RecordFrameGenInputs(uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_outputWidth, uint32_t a_outputHeight,
	float a_jitterX, float a_jitterY, bool a_depthCopy, bool* a_queued)
{
	using RenderGraph::Engine::Native::ExternalImageInfo;
	*a_queued = false;
	sl::FrameToken* token = RenderFrameToken();
	if (!token)
		return sl::Result::eOk;
	// One prepare a frame.
	static uint32_t s_queuedFrame = UINT32_MAX;
	const uint32_t frame = g_sl.renderFrameId.load(std::memory_order_acquire);
	if (s_queuedFrame == frame)
		return sl::Result::eOk;
	// Frame generation's own viewport, apart from the upscalers' tags and constants.
	const sl::ViewportHandle viewport{ 1 };
	sl::Constants consts;
	if (!cs_BuildConstants(consts, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY))
		return sl::Result::eOk;
	if (const sl::Result constantsRes = g_sl.slSetConstants(consts, *token, viewport); constantsRes != sl::Result::eOk) {
		logger::error("[Streamline] slSetConstants failed for viewport 1 (result {})", static_cast<int>(constantsRes));
		return constantsRes;
	}

	const bool d3d12 = RenderGraph::Backend::IsD3D12();
	auto record = [=](void* a_list, std::span<const ExternalImageInfo> a_infos) {
		std::array<sl::Resource, 3> resources{};
		std::array<sl::SubresourceRange, 3> ranges{};
		for (std::size_t i = 0; i < a_infos.size() && i < resources.size(); ++i) {
			const auto& info = a_infos[i];
			if (d3d12) {
				resources[i] = sl::Resource{ sl::ResourceType::eTex2d, info.native, static_cast<uint32_t>(info.state) };
			} else {
				resources[i] = sl::Resource{ sl::ResourceType::eTex2d, info.native, nullptr, reinterpret_cast<void*>(info.view), static_cast<uint32_t>(info.state) };
				resources[i].width = info.width;
				resources[i].height = info.height;
				resources[i].nativeFormat = info.format;
				resources[i].mipLevels = info.mips;
				resources[i].arrayLayers = info.layers;
				resources[i].usage = info.usage;
				ranges[i].aspectMask = cs_ImageAspect(static_cast<VkFormat>(info.format));
				ranges[i].baseMipLevel = 0;
				ranges[i].levelCount = info.mips;
				ranges[i].baseArrayLayer = 0;
				ranges[i].layerCount = info.layers;
				resources[i].next = &ranges[i];
			}
		}
		sl::Extent renderExtent{ 0, 0, a_renderWidth, a_renderHeight };
		sl::Extent outputExtent{ 0, 0, a_outputWidth, a_outputHeight };
		// Lifecycles that make no copy: the prepare reads the depth and the motion vectors in this list, and the hudless stays as it
		// is until the present. Streamline's copies for eOnlyValidNow are never moved out of UNDEFINED on Vulkan.
		std::array<sl::ResourceTag, 3> tags{
			sl::ResourceTag{ &resources[0], sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
			sl::ResourceTag{ &resources[1], sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
			sl::ResourceTag{ &resources[2], sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &outputExtent }
		};
		auto* commandBuffer = static_cast<sl::CommandBuffer*>(a_list);
		if (const sl::Result tagRes = g_sl.slSetTagForFrame(*token, viewport, tags.data(), static_cast<uint32_t>(tags.size()), commandBuffer); tagRes != sl::Result::eOk) {
			logger::error("[Streamline] slSetTagForFrame failed for FSR-FG's inputs (result {})", static_cast<int>(tagRes));
			return false;
		}
		const sl::BaseStructure* inputs[] = { &viewport };
		const sl::Result evalRes = g_sl.slEvaluateFeature(sl::kFeatureFSR_G, *token, inputs, static_cast<uint32_t>(std::size(inputs)), commandBuffer);
		if (evalRes != sl::Result::eOk && evalRes != sl::Result::eWarnOutOfVRAM) {
			logger::error("[Streamline] slEvaluateFeature failed for FSR-FG's inputs (result {})", static_cast<int>(evalRes));
			return false;
		}
		return true;
	};
	if (!ORGUpscaling::Get().QueueFrameGenInputs("Streamline FSR-FG inputs", std::move(record), a_depthCopy))
		return sl::Result::eOk;
	static std::once_flag logged;
	std::call_once(logged, [] { logger::info("[Streamline] FSR-FG's inputs are the UI stage's pass"); });
	*a_queued = true;
	s_queuedFrame = frame;
	return sl::Result::eOk;
}

/**
 * @brief DLSS-G reads the options' viewport, where the upscalers set the frame's constants. Without an upscaler this sets them,
 * once a frame. False when the frame has none.
 */
static bool cs_EnsureDLSSGConstants(uint32_t a_displayWidth, uint32_t a_displayHeight, float a_jitterX, float a_jitterY)
{
	sl::FrameToken* token = RenderFrameToken();
	if (!token)
		return false;
	const uint32_t frame = g_sl.renderFrameId.load(std::memory_order_acquire);
	if (g_viewport0ConstantsFrame.load(std::memory_order_acquire) == frame)
		return true;
	sl::Constants consts;
	if (!cs_BuildConstants(consts, a_displayWidth, a_displayHeight, a_jitterX, a_jitterY))
		return false;
	if (const sl::Result constantsRes = g_sl.slSetConstants(consts, *token, g_sl.viewport); constantsRes != sl::Result::eOk) {
		logger::error("[Streamline] slSetConstants failed for DLSS-G's viewport (result {})", static_cast<int>(constantsRes));
		return false;
	}
	g_viewport0ConstantsFrame.store(frame, std::memory_order_release);
	return true;
}

/**
 * @brief DLSS-G's tags as the UI stage's pass, after the hudless copy (ORGUpscaling::QueueFrameGenInputs): the depth, motion
 * vector and hudless tags on the pass's command list. Each is tagged valid only now, so Streamline copies it in the state the
 * pass declares, and DLSS-G reads the copies at the present. DLSS-G has no evaluate. Everything the recording uses is captured
 * by value, so a replayed recording tags again.
 */
static sl::Result cs_RecordDLSSGInputs(uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_displayWidth, uint32_t a_displayHeight,
	bool a_depthCopy, bool* a_queued)
{
	using RenderGraph::Engine::Native::ExternalImageInfo;
	*a_queued = false;
	sl::FrameToken* token = RenderFrameToken();
	if (!token)
		return sl::Result::eOk;
	static uint32_t s_queuedFrame = UINT32_MAX;
	const uint32_t frame = g_sl.renderFrameId.load(std::memory_order_acquire);
	if (s_queuedFrame == frame)
		return sl::Result::eOk;
	const sl::ViewportHandle viewport = g_sl.viewport;

	const bool d3d12 = RenderGraph::Backend::IsD3D12();
	auto record = [=](void* a_list, std::span<const ExternalImageInfo> a_infos) {
		std::array<sl::Resource, 3> resources{};
		std::array<sl::SubresourceRange, 3> ranges{};
		for (std::size_t i = 0; i < a_infos.size() && i < resources.size(); ++i) {
			const auto& info = a_infos[i];
			if (d3d12) {
				resources[i] = sl::Resource{ sl::ResourceType::eTex2d, info.native, static_cast<uint32_t>(info.state) };
			} else {
				resources[i] = sl::Resource{ sl::ResourceType::eTex2d, info.native, nullptr, reinterpret_cast<void*>(info.view), static_cast<uint32_t>(info.state) };
				resources[i].width = info.width;
				resources[i].height = info.height;
				resources[i].nativeFormat = info.format;
				resources[i].mipLevels = info.mips;
				resources[i].arrayLayers = info.layers;
				resources[i].usage = info.usage;
				ranges[i].aspectMask = cs_ImageAspect(static_cast<VkFormat>(info.format));
				ranges[i].baseMipLevel = 0;
				ranges[i].levelCount = info.mips;
				ranges[i].baseArrayLayer = 0;
				ranges[i].layerCount = info.layers;
				resources[i].next = &ranges[i];
			}
		}
		sl::Extent renderExtent{ 0, 0, a_renderWidth, a_renderHeight };
		sl::Extent displayExtent{ 0, 0, a_displayWidth, a_displayHeight };
		std::array<sl::ResourceTag, 3> tags{
			sl::ResourceTag{ &resources[0], sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent },
			sl::ResourceTag{ &resources[1], sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent },
			sl::ResourceTag{ &resources[2], sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eOnlyValidNow, &displayExtent }
		};
		auto* commandBuffer = static_cast<sl::CommandBuffer*>(a_list);
		if (const sl::Result tagRes = g_sl.slSetTagForFrame(*token, viewport, tags.data(), static_cast<uint32_t>(tags.size()), commandBuffer); tagRes != sl::Result::eOk) {
			logger::error("[Streamline] slSetTagForFrame failed for DLSS-G's inputs (result {})", static_cast<int>(tagRes));
			return false;
		}
		return true;
	};
	if (!ORGUpscaling::Get().QueueFrameGenInputs("Streamline DLSS-G inputs", std::move(record), a_depthCopy))
		return sl::Result::eOk;
	static std::once_flag logged;
	std::call_once(logged, [] { logger::info("[Streamline] DLSS-G's inputs are the UI stage's pass"); });
	*a_queued = true;
	s_queuedFrame = frame;
	return sl::Result::eOk;
}

bool Streamline::EvaluateFSRFrameGen(ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	ID3D11Resource* a_hudlessColor,
	uint32_t a_renderWidth, uint32_t a_renderHeight,
	uint32_t a_outputWidth, uint32_t a_outputHeight,
	float a_jitterX, float a_jitterY, bool a_depthCopy)
{
	// Isolate FSR frame-generation preparation from viewport 0 upscaling tags and constants.
	// Graph modes record the prepare inside the UI stage's epoch, as the upscalers' evaluates are in the post stage's, so no command
	// buffer of its own follows an epoch. The interpolation runs at present, behind DXVK's presenter blit in guest (render-graph.md,
	// "Hazard: external Vulkan work directly after a graph epoch"). The interop ring below runs only without the graph.
	if (!initialized || !featureFSRFG)
		return false;
	if (!a_depth || !a_motionVectors || !a_hudlessColor)
		return false;

	// Graph modes: the UI stage's pass after the hudless copy. Plain D3D11 mode keeps the interop ring below.
	if (ORGUpscaling::Get().RecordsFrameGenInputs()) {
		bool queued = false;
		const sl::Result res = cs_RecordFrameGenInputs(a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY, a_depthCopy, &queued);
		if (queued)
			g_sl.fsrfgPreparedThisFrame.store(true, std::memory_order_release);
		static sl::Result s_loggedPassRes = sl::Result::eErrorNotInitialized;
		if (res != s_loggedPassRes) {
			s_loggedPassRes = res;
			logger::info("[Streamline] FSR FG-prepare (UI stage pass) result={} render={}x{}", static_cast<int>(res), a_renderWidth, a_renderHeight);
		}
		return res == sl::Result::eOk && queued;
	}

	auto* dxvk = DXVKInterop::GetSingleton();
	if (!dxvk->CommandResourcesReady())
		return false;

	bool evaluationSubmitted = false;
	bool accepted = false;
	// FSR-FG interpolates on its own viewport, separate from the viewport that carries the
	// swapchain-level options. Evaluating on the options viewport instead was measured worse:
	// present rate ran away to 85 fps against a 10 fps render and the image got darker still.
	const sl::ViewportHandle fgViewport{ 1 };
	const sl::Result evalRes = cs_EvaluateFeatureCore(sl::kFeatureFSR_G, fgViewport,
		nullptr, nullptr, a_depth, a_motionVectors,
		a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY,
		a_hudlessColor, &evaluationSubmitted);
	accepted = evalRes == sl::Result::eOk && evaluationSubmitted;

	if (accepted)
		g_sl.fsrfgPreparedThisFrame.store(true, std::memory_order_release);

	static sl::Result s_loggedRes = sl::Result::eErrorNotInitialized;
	if (evalRes != s_loggedRes) {
		s_loggedRes = evalRes;
		logger::info("[Streamline] FSR FG-prepare result={} render={}x{}", static_cast<int>(evalRes), a_renderWidth, a_renderHeight);
	}
	return accepted;
}

bool Streamline::EnsureFSRFGPresentState()
{
	// The FSR-FG counterpart to EnsureDLSSGPresentTag.
	//
	// BeginRenderFrame discards any stale prepared frame, but it is driven from
	// Main_UpdateJitter, a 3D render-path hook that does not run on the main menu or while the
	// game is otherwise not rendering a scene. EvaluateFSRFrameGen does not run there either --
	// there is no hudless colour, depth or motion vector to hand FFX. So on those frames nothing
	// discards and nothing prepares, and FFX happily keeps interpolating whatever it last held:
	// measured on the main menu as a black screen presenting at 113 fps against a 10 fps render,
	// which also reads as severe input lag.
	//
	// Discard whatever FFX still holds so it does not keep re-presenting a stale interpolation.
	//
	// Two alternatives were measured and are worse: gating sl.fsr_g's `enabled` option off drove
	// the FFX swapchain to 642 fps against a 10 fps render, and doing nothing at all left it at
	// 113 fps. This keeps it at a clean 2x.
	//
	// Note none of these fix the HDR darkness -- that is independent of interpolation entirely
	// (it reproduces with interpolation disabled). See cs-fsrfg-hdr-black in memory.
	if (!initialized || !featureFSRFG ||
		!g_fsrfgCurrentlyLoaded.load(std::memory_order_acquire))
		return false;

	const bool prepared = g_sl.fsrfgPreparedThisFrame.load(std::memory_order_acquire);

	{
		static bool s_lastPrepared = true;
		if (s_lastPrepared != prepared) {
			s_lastPrepared = prepared;
			if (prepared)
				logger::info("[Streamline] FSR-FG interpolation inputs restored");
			else
				logger::warn("[Streamline] FSR-FG has no interpolation inputs - discarding prepared frames");
		}
	}

	// Native mode: no discard from the render thread (BeginRenderFrame).
	if (!prepared && !native)
		(void)DiscardFSRFrameGenerationPreparedFrame();

	return prepared;
}

bool Streamline::SetDLSSGMode(bool a_enable, uint32_t a_displayWidth, uint32_t a_displayHeight,
	uint32_t a_numFramesToGenerate, bool a_autoMode, bool a_dynamic, float a_dynamicTargetFps)
{
	if (!initialized || !featureDLSSG)
		return false;

	// Do not call the options entry point while DLSS-G is runtime-unloaded.
	if (!g_dlssgCurrentlyLoaded.load(std::memory_order_acquire))
		return false;

	// Clamp the requested multiplier to the reported hardware limit.
	const uint32_t maxFrames = g_sl.dlssgMaxFramesToGenerate.load(std::memory_order_acquire);
	uint32_t numFrames = a_numFramesToGenerate < 1u ? 1u : a_numFramesToGenerate;
	if (maxFrames > 0u && numFrames > maxFrames)
		numFrames = maxFrames;

	// Reissue options each frame; cached values only suppress duplicate logging.
	const bool changed = !(g_sl.dlssgModeCached && g_sl.dlssgModeOn == a_enable &&
		g_sl.dlssgCachedNumFrames == numFrames && g_sl.dlssgCachedAuto == a_autoMode &&
		g_sl.dlssgCachedDynamic == a_dynamic && g_sl.dlssgCachedDynamicFps == a_dynamicTargetFps &&
		g_sl.dlssgCachedDisplayW == a_displayWidth && g_sl.dlssgCachedDisplayH == a_displayHeight);
	const bool wasModeOn = g_sl.dlssgModeOn;

	bool succeeded = false;
	sl::DLSSGOptions options{};
	options.mode = !a_enable ? sl::DLSSGMode::eOff :
	               a_dynamic ? sl::DLSSGMode::eDynamic :
	               a_autoMode ? sl::DLSSGMode::eAuto :
	                            sl::DLSSGMode::eOn;
	options.numFramesToGenerate = numFrames;
	if (a_dynamic)
		options.dynamicTargetFrameRate = a_dynamicTargetFps;
	// Retain resources across temporary loading-screen and menu disables.
	options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
	options.mvecDepthWidth = a_displayWidth;
	options.mvecDepthHeight = a_displayHeight;
	options.colorWidth = a_displayWidth;
	options.colorHeight = a_displayHeight;
	// Volatile inputs are copied into Streamline-owned resources before present.
	//
	// eBlockNoClientQueues is the faster-sounding option and was what this used, but Streamline
	// only permits it if the client waits on DLSSGState::inputsProcessingCompletionFence before
	// modifying or destroying any resource tagged as a DLSS-G input. CS never reads that fence,
	// so it can overwrite depth, motion vectors or the hudless colour while DLSS-G is still
	// consuming them for the previously presented frame. The symptom of that race is an
	// occasional corrupt generated frame rather than a measurable slowdown.
	//
	// The queue parallelism it buys does not show up here in any case, and the two things it
	// might plausibly have bought were checked separately. It does not raise throughput: with
	// eBlockNoClientQueues the rendered rate stayed at exactly 30.0 fps against a 60 Hz mode,
	// identical to the default, because what pins the rendered rate is sl.dlss_g pacing presents
	// to the display refresh -- not the client queue being blocked. (Forcing a tearing present
	// mode and forcing eDynamic with a 240 fps target were also both measured and changed
	// nothing; the latter simply stopped generating.) Nor does it smooth delivery: six paired
	// runs at the refresh rate, a fresh game instance each, were indistinguishable -- frame-time
	// deviation 0.012 / 0.014 / 0.012 ms against 0.013 / 0.014 / 0.019 ms, with GPU-busy differences
	// swamped by which way the camera happened to be facing. The mode was trading a correctness
	// guarantee for nothing measurable, so take the documented default, whose contract CS meets.
	options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
	const sl::Result res = g_sl.slDLSSGSetOptions(g_sl.viewport, options);
	if (res != sl::Result::eOk) {
		if (changed)
			logger::warn("[Streamline] slDLSSGSetOptions failed (result {})", static_cast<int>(res));
	} else {
		succeeded = true;
		g_sl.dlssgModeCached = true;
		g_sl.dlssgModeOn = a_enable;
		g_sl.dlssgCachedNumFrames = numFrames;
		g_sl.dlssgCachedAuto = a_autoMode;
		g_sl.dlssgCachedDynamic = a_dynamic;
		g_sl.dlssgCachedDynamicFps = a_dynamicTargetFps;
		g_sl.dlssgCachedDisplayW = a_displayWidth;
		g_sl.dlssgCachedDisplayH = a_displayHeight;
		if (!a_enable || !wasModeOn)
			g_sl.dlssgCloneTagsPrimed.store(false, std::memory_order_release);
		if (changed)
			logger::info("[Streamline] DLSS-G mode={} ({}) numFrames={} targetFps={} (max {}) display={}x{}", a_enable,
				!a_enable ? "off" : a_dynamic ? "dynamic" : a_autoMode ? "auto" : "on", numFrames, a_dynamicTargetFps, maxFrames,
				a_displayWidth, a_displayHeight);
	}
	return succeeded;
}

bool Streamline::SetFSRFrameGen(bool a_enable, bool a_hdr,
	bool a_debugView, bool a_debugTearLines, bool a_debugPacingLines, bool a_onlyPresentGenerated)
{
	// The caller retries until the runtime-loaded plugin accepts the option.
	if (!initialized || !featureFSRFG || !g_sl.slFSRFrameGenerationSetOptions)
		return false;
	if (!g_fsrfgCurrentlyLoaded.load(std::memory_order_acquire))
		return false;

	bool ok = false;
	sl::FSRFrameGenOptions options{};
	options.enabled = a_enable ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	options.colorBuffersHDR = a_hdr ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	options.debugView = a_debugView ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	options.debugTearLines = a_debugTearLines ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	options.debugPacingLines = a_debugPacingLines ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	options.onlyPresentGenerated = a_onlyPresentGenerated ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	// FFX places its interpolated frame at (average frametime - variance * varianceFactor -
	// safetyMarginInMs), not at the midpoint. Cutting that subtraction roughly halves the visible
	// hitch rate when a frame cap is in force -- display intervals more than 10 ms off the mean,
	// over the settled half of ten captures of the capped bench:
	//
	//     FFX defaults 0.1/0.1   0.84% of frames        this   0.20%
	//
	// See tools/pacing/README.md for the uncapped measurements and why this pair is used there too.
	options.pacingSafetyMarginMs = 0.01f;
	options.pacingVarianceFactor = 0.0f;
	// Native mode replaces the swap chain itself (NativePresenter). Guest leaves the recreate trigger to the plugin.
	options.hostRecreatesSwapchain = native ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	const sl::Result res = g_sl.slFSRFrameGenerationSetOptions(g_sl.viewport, options);
	if (res != sl::Result::eOk) {
		logger::error("[Streamline] slFSRFrameGenerationSetOptions failed (result {})", static_cast<int>(res));
	} else {
		ok = true;
		g_fsrfgOwnsPresent.store(a_enable, std::memory_order_release);
		if (!a_enable)
			g_sl.frameGenerationMultiplier.store(1, std::memory_order_release);
		logger::info("[Streamline] FSR frame generation {} (colorBuffersHDR={})",
			a_enable ? "enabled" : "disabled", a_hdr);
	}
	return ok;
}

void Streamline::CaptureFSRFrameGenState()
{
	if (!initialized || !featureFSRFG || !g_sl.slFSRGetFrameGenState)
		return;
	sl::FSRFrameGenState state{};
	const sl::Result res = g_sl.slFSRGetFrameGenState(g_sl.viewport, state);
	if (res == sl::Result::eOk) {
		g_sl.frameGenerationMultiplier.store(
			std::max(state.numFramesActuallyPresented, 1u), std::memory_order_release);
		g_sl.fsrTotalPresentedFrames.store(state.totalPresentedFrames, std::memory_order_release);
		// Native mode records each frame's prepare and its present on the submission thread, in order. A present that found a
		// frame prepared for another one means that order broke.
		if (native && state.foreignPreparedFrames != 0)
			stl::report_and_fail(fmt::format("[Streamline] FSR-FG presented {} frame(s) with another frame's prepared inputs; the native submission order broke",
				state.foreignPreparedFrames));
		// FSR-FG had no equivalent of the DLSS-G present-state log, so "frame generation is on
		// but generating nothing" was invisible on this path and the overlay's Post-FG FPS was
		// the only clue. Sample on the same cadence DLSS-G uses.
		// Report every CHANGE in the presented count. A periodic sample cannot answer
		// "is frame generation dropping out while it is switched on", because it cannot
		// distinguish a steady 1 from a 2 that briefly fell to 1 between samples.
		static uint32_t s_fsrLastPresented = UINT32_MAX;
		if (s_fsrLastPresented != state.numFramesActuallyPresented) {
			const uint32_t prev = s_fsrLastPresented;
			s_fsrLastPresented = state.numFramesActuallyPresented;
			if (prev != UINT32_MAX && state.numFramesActuallyPresented < 2u)
				logger::warn("[Streamline] FSR-FG stopped generating: presenting {} (was {}), total presented {}",
					state.numFramesActuallyPresented, prev, state.totalPresentedFrames);
			else
				logger::info("[Streamline] FSR-FG presenting {} frame(s) (was {}), total presented {}",
					state.numFramesActuallyPresented, prev, state.totalPresentedFrames);
		}
	} else {
		static sl::Result s_lastFsrStateRes = sl::Result::eOk;
		if (res != s_lastFsrStateRes) {
			s_lastFsrStateRes = res;
			logger::warn("[Streamline] slFSRGetFrameGenState failed (result {}) - Post-FG FPS falls back to an estimate",
				static_cast<int>(res));
		}
	}
}

uint64_t Streamline::GetTotalPresentedFrames() const
{
	return g_sl.fsrTotalPresentedFrames.load(std::memory_order_acquire);
}

void Streamline::QueryDLSSGCapabilities()
{
	// Streamline requires this state query on the present thread.
	if (!initialized || !featureDLSSG ||
		!g_dlssgCurrentlyLoaded.load(std::memory_order_acquire))
		return;
	if (g_sl.dlssgMaxFramesToGenerate.load(std::memory_order_acquire) != 0u)
		return;
	sl::DLSSGState state{};
	if (g_sl.slDLSSGGetState(g_sl.viewport, state, nullptr) == sl::Result::eOk && state.numFramesToGenerateMax > 0u) {
		g_sl.dlssgMaxFramesToGenerate.store(state.numFramesToGenerateMax, std::memory_order_release);
		g_sl.dlssgDynamicSupported.store(state.bIsDynamicMFGSupported == sl::Boolean::eTrue, std::memory_order_release);
		logger::info("[Streamline] DLSS-G numFramesToGenerateMax = {} (max {}x multiplier), DynamicMFG supported = {}",
			state.numFramesToGenerateMax, state.numFramesToGenerateMax + 1u, state.bIsDynamicMFGSupported == sl::Boolean::eTrue);
	}
}

uint32_t Streamline::GetDLSSGMaxFramesToGenerate() const
{
	return g_sl.dlssgMaxFramesToGenerate.load(std::memory_order_acquire);
}

uint32_t Streamline::GetFrameGenerationMultiplier() const
{
	return g_sl.frameGenerationMultiplier.load(std::memory_order_acquire);
}

bool Streamline::IsDLSSGVsyncSupported() const
{
	return g_sl.dlssgVsyncSupported.load(std::memory_order_acquire);
}

bool Streamline::IsDLSSGDynamicSupported() const
{
	return g_sl.dlssgDynamicSupported.load(std::memory_order_acquire);
}

// Names the precondition that pushed DLSS-G onto the passthrough path. Every early return in
// TagDLSSGResources used to be silent, which made "frame generation is on but nothing is
// generated" -- which still costs the latency of the frame-generation present path -- look
// identical to a dozen unrelated causes. Logs only when the reason changes, so it cannot spam.
static void cs_NoteDlssgTagSkip(const char* a_reason)
{
	static const char* s_last = nullptr;
	if (s_last == a_reason)
		return;
	const char* const prev = s_last;
	s_last = a_reason;
	if (a_reason)
		logger::warn("[Streamline] DLSS-G tagging real inputs SKIPPED ({}) - passthrough present, no frames generated", a_reason);
	else if (prev)
		logger::info("[Streamline] DLSS-G tagging real inputs again");
}

void Streamline::TagDLSSGResources(
ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	ID3D11Resource* a_hudlessColor, uint32_t a_renderWidth, uint32_t a_renderHeight,
	uint32_t a_displayWidth, uint32_t a_displayHeight, float a_jitterX, float a_jitterY, bool a_depthCopy)
{
	// DLSS-G interpolates from these tags at present, through Streamline's present hook. In guest that work follows DXVK's presenter
	// blit, which binds image descriptors, and the separator the frame anchors run after each late epoch (render-graph.md, "Hazard:
	// external Vulkan work directly after a graph epoch"). Graph modes record the inputs inside the UI stage's epoch.
	if (!initialized || !featureDLSSG) {
		cs_NoteDlssgTagSkip("DLSS-G unavailable");
		return;
	}
	if (!a_depth || !a_motionVectors) {
		cs_NoteDlssgTagSkip("game gave no depth or motion-vector target");
		return;
	}

	// Graph modes: the UI stage's pass after the hudless copy. Plain D3D11 mode keeps the interop ring below.
	if (ORGUpscaling::Get().RecordsFrameGenInputs() || native) {
		// Every gameplay frame has its constants, tagged or not.
		const bool constants = cs_EnsureDLSSGConstants(a_displayWidth, a_displayHeight, a_jitterX, a_jitterY);
		if (!a_hudlessColor || !ORGUpscaling::Get().RecordsFrameGenInputs()) {
			cs_NoteDlssgTagSkip("the graph holds no hudless colour");
			ClearDLSSGTags();
			return;
		}
		if (!g_sl.dlssgCloneTagsPrimed.load(std::memory_order_acquire)) {
			cs_NoteDlssgTagSkip("clone tags not primed yet");
			ClearDLSSGTags();
			return;
		}
		if (!constants) {
			cs_NoteDlssgTagSkip("the frame has no constants");
			ClearDLSSGTags();
			return;
		}
		bool queued = false;
		(void)cs_RecordDLSSGInputs(a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, a_depthCopy, &queued);
		if (queued) {
			g_sl.dlssgTaggedThisFrame = true;
			cs_NoteDlssgTagSkip(nullptr);
		} else {
			cs_NoteDlssgTagSkip("the inputs pass is not scheduled yet");
			ClearDLSSGTags();
		}
		return;
	}

	auto* dxvk = DXVKInterop::GetSingleton();
	if (!dxvk->CommandResourcesReady()) {
		cs_NoteDlssgTagSkip("interop command resources not ready");
		return;
	}
	if (!g_sl.dlssgCloneTagsPrimed.load(std::memory_order_acquire)) {
		cs_NoteDlssgTagSkip("clone tags not primed yet");
		ClearDLSSGTags();
		return;
	}

	sl::FrameToken* token = RenderFrameToken();
	if (!token) {
		cs_NoteDlssgTagSkip("no render frame token");
		return;
	}

	VkDevice vkDevice = dxvk->GetDevice();
	const auto getProcAddr = dxvk->GetDeviceProcAddr();
	auto vkCreateImageView = getProcAddr ? reinterpret_cast<PFN_vkCreateImageView>(getProcAddr(vkDevice, "vkCreateImageView")) : nullptr;
	auto vkDestroyImageView = getProcAddr ? reinterpret_cast<PFN_vkDestroyImageView>(getProcAddr(vkDevice, "vkDestroyImageView")) : nullptr;
	if (!vkCreateImageView || !vkDestroyImageView)
		return;
	ID3D11Resource* resources[] = { a_depth, a_motionVectors, a_hudlessColor };
	VkImageView views[3]{};
	uint32_t viewCount = 0;
	const auto destroyViews = [&]() {
		return cs_DestroyViews(dxvk, vkDevice, vkDestroyImageView, views, viewCount,
			resources, static_cast<uint32_t>(std::size(resources)));
	};

	const auto makeResource = [&](ID3D11Resource* a_res, sl::Resource& a_out,
		                          sl::SubresourceRange& a_subresource) {
		if (viewCount >= std::size(views))
			return false;
		VkImageView& view = views[viewCount];
		if (!cs_WrapInteropImage(dxvk, vkDevice, vkCreateImageView, a_res, a_out, a_subresource, view))
			return false;
		++viewCount;
		return true;
	};

	sl::Resource depthRes{}, mvecRes{};
	sl::SubresourceRange depthRange{}, mvecRange{}, hudlessRange{};
	if (!makeResource(a_depth, depthRes, depthRange) ||
		!makeResource(a_motionVectors, mvecRes, mvecRange)) {
		cs_NoteDlssgTagSkip("could not wrap depth/motion-vector resources for Vulkan");
		destroyViews();
		return;
	}

	sl::Extent extent{};
	extent.width = a_renderWidth;
	extent.height = a_renderHeight;

	sl::ResourceTag tags[3];
	uint32_t tagCount = 0;
	tags[tagCount++] = { &depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent };
	tags[tagCount++] = { &mvecRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent };

	// HUD-less color uses display dimensions rather than the render subrect.
	sl::Extent displayExtent{};
	displayExtent.width = a_displayWidth;
	displayExtent.height = a_displayHeight;
	sl::Resource hudlessRes{};
	const uint32_t viewsBeforeHudless = viewCount;
	if (a_hudlessColor) {
		if (makeResource(a_hudlessColor, hudlessRes, hudlessRange)) {
			tags[tagCount++] = { &hudlessRes, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &displayExtent };
		} else if (viewCount != viewsBeforeHudless) {
			destroyViews();
			return;
		} else {
			tags[tagCount++] = { nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eOnlyValidNow, nullptr };
		}
	} else {
		// Clear stale HUD-less input when capture is unavailable.
		tags[tagCount++] = { nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eOnlyValidNow, nullptr };
	}

	sl::Result tagResult = sl::Result::eErrorNotInitialized;
	if (cs_SubmitPresentTags(dxvk, *token, g_sl.viewport, tags, tagCount,
			views, viewCount, resources, static_cast<uint32_t>(std::size(resources)), tagResult)) {
		g_sl.dlssgTaggedThisFrame = true;
		cs_NoteDlssgTagSkip(nullptr);
	} else {
		cs_NoteDlssgTagSkip("tag submission rejected");
		destroyViews();
		logger::error("[Streamline] DLSS-G present tagging failed (last tag result {})",
			static_cast<int>(tagResult));
	}
}

void Streamline::ClearDLSSGTags()
{
	if (!initialized || !featureDLSSG)
		return;

	sl::FrameToken* token = RenderFrameToken();
	if (!token)
		return;

	// Null tags force passthrough when interpolation inputs are unavailable.
	sl::ResourceTag tags[] = {
		sl::ResourceTag{ nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, nullptr },
		sl::ResourceTag{ nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, nullptr },
		sl::ResourceTag{ nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eOnlyValidNow, nullptr },
	};
	// Native mode: null tags copy nothing, so they need no command list. The inputs pass did not run for this frame.
	if (native) {
		if (const sl::Result tagResult = g_sl.slSetTagForFrame(*token, g_sl.viewport, tags, static_cast<uint32_t>(std::size(tags)), nullptr); tagResult == sl::Result::eOk)
			g_sl.dlssgTaggedThisFrame = true;
		else
			logger::error("[Streamline] DLSS-G passthrough tags failed (result {})", static_cast<int>(tagResult));
		return;
	}
	auto* dxvk = DXVKInterop::GetSingleton();
	if (!dxvk->CommandResourcesReady())
		return;
	sl::Result tagResult = sl::Result::eErrorNotInitialized;
	if (cs_SubmitPresentTags(dxvk, *token, g_sl.viewport, tags,
			static_cast<uint32_t>(std::size(tags)), nullptr, 0, nullptr, 0, tagResult)) {
		g_sl.dlssgTaggedThisFrame = true;
	} else {
		logger::error("[Streamline] DLSS-G passthrough tag submission failed (result {})",
			static_cast<int>(tagResult));
	}
}

bool Streamline::EnsureDLSSGPresentTag()
{
	// Supply passthrough tags when the render pass did not provide interpolation inputs.
	if (!initialized || !featureDLSSG ||
		!g_dlssgCurrentlyLoaded.load(std::memory_order_acquire))
		return false;
	// Track the passthrough fallback separately from the reasons above: this also catches the
	// cases where TagDLSSGResources was never called at all (paused, a menu is open, or the
	// presenter was not ready), which otherwise leave no trace and read in the log exactly like
	// healthy frame generation while generating nothing.
	const bool hadRealTags = g_sl.dlssgTaggedThisFrame;
	if (!hadRealTags)
		ClearDLSSGTags();
	{
		static bool s_lastHadRealTags = true;
		if (s_lastHadRealTags != hadRealTags) {
			s_lastHadRealTags = hadRealTags;
			if (hadRealTags)
				logger::info("[Streamline] DLSS-G interpolation inputs restored");
			else
				logger::warn("[Streamline] DLSS-G falling back to passthrough tags - render pass submitted no interpolation inputs this frame");
		}
	}
	return g_sl.dlssgTaggedThisFrame;
}

bool Streamline::CompleteSwapchainTeardown()
{
	return SwapchainTornDown();
}

void Streamline::TurnDLSSGOffBeforeSwapchainChange()
{
	if (!initialized || !native || !featureDLSSG || !g_dlssgCurrentlyLoaded.load(std::memory_order_acquire) || !g_sl.dlssgModeOn)
		return;
	// Streamline asks for the mode off before any swap chain change. The presents already queued take it, then the change runs.
	if (!SetDLSSGMode(false, g_sl.dlssgCachedDisplayW, g_sl.dlssgCachedDisplayH))
		stl::report_and_fail("[Streamline] DLSS-G refused its mode off before a swap chain change");
	logger::info("[Streamline] DLSS-G mode off before a swap chain change");
}

void Streamline::SetDLSSGDesiredLoaded(bool a_loaded)
{
	g_dlssgDesiredLoaded.store(a_loaded, std::memory_order_release);
}

bool Streamline::IsDLSSGLoaded() const
{
	return g_dlssgCurrentlyLoaded.load(std::memory_order_acquire);
}

bool Streamline::IsDLSSGLoadSettled() const
{
	return g_dlssgDesiredLoaded.load(std::memory_order_acquire) ==
	       g_dlssgCurrentlyLoaded.load(std::memory_order_acquire);
}

void Streamline::SetFSRFGDesiredLoaded(bool a_loaded)
{
	g_fsrfgDesiredLoaded.store(a_loaded, std::memory_order_release);
}

bool Streamline::IsFSRFGLoaded() const
{
	return g_fsrfgCurrentlyLoaded.load(std::memory_order_acquire);
}

bool Streamline::IsFSRFGLoadSettled() const
{
	return g_fsrfgDesiredLoaded.load(std::memory_order_acquire) ==
	       g_fsrfgCurrentlyLoaded.load(std::memory_order_acquire);
}

bool Streamline::IsFSRFGPresentOwner() const
{
	return g_fsrfgOwnsPresent.load(std::memory_order_acquire);
}
