// Frame generation (DLSS-G and FSR-FG): the plugins' load changes, their options and state, and each frame's inputs.

#include "StreamlineInternal.h"

#include "../../Globals.h"
#include "../../RenderGraph/Fatal.h"
#include "../../RenderGraph/Native/Native.h"
#include "../../RenderGraph/RenderGraphRuntime.h"
#include "../../State.h"
#include "../../Utils/Logging.h"
#include "UpscalingPasses.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <span>
#include <utility>

using namespace StreamlineDetail;

namespace StreamlineDetail
{
	bool cs_FindDLSSGFunctions()
	{
		const bool options = cs_FindFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", g_sl.slDLSSGSetOptions);
		return cs_FindFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", g_sl.slDLSSGGetState) && options;
	}

	bool cs_FindFSRFrameGenFunctions()
	{
		const bool options = cs_FindFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationSetOptions", g_sl.slFSRFrameGenerationSetOptions);
		const bool state = cs_FindFunction(sl::kFeatureFSR_G, "slFSRGetFrameGenState", g_sl.slFSRGetFrameGenState);
		return cs_FindFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationCompleteSwapchainTeardown", g_sl.slFSRFrameGenerationCompleteSwapchainTeardown) && options && state;
	}
}

namespace
{
	bool Loaded(FrameGen::Method a_method)
	{
		return g_loadedGenerator.load(std::memory_order_acquire) == a_method;
	}

	/** @brief kNone does nothing. */
	bool SetLoaded(FrameGen::Method a_method, bool a_loaded)
	{
		if (a_method == FrameGen::Method::kNone)
			return true;
		const sl::Feature feature = a_method == FrameGen::Method::kDLSSG ? sl::kFeatureDLSS_G : sl::kFeatureFSR_G;
		return g_sl.slSetFeatureLoaded && g_sl.slSetFeatureLoaded(feature, a_loaded) == sl::Result::eOk;
	}
}

namespace
{
	/** @brief What DLSS-G says of the present it just made. Submission thread, behind that present. */
	void ReadPresentState()
	{
		if (!Loaded(FrameGen::Method::kDLSSG) || !g_sl.dlssgPresentsOn)
			return;
		sl::DLSSGState state{};
		if (g_sl.slDLSSGGetState(g_sl.viewport, state, nullptr) == sl::Result::eOk) {
			// A DLSS-G that does not generate is silent otherwise, and simply halves the frame rate.
			static uint32_t s_dlssgLastPresented = UINT32_MAX;
			if (const uint32_t prev = std::exchange(s_dlssgLastPresented, state.numFramesActuallyPresented);
				prev != state.numFramesActuallyPresented && prev != UINT32_MAX && state.numFramesActuallyPresented < 2u)
				logger::warn("[Streamline] DLSS-G stopped generating: presenting {} (was {})",
					state.numFramesActuallyPresented, prev);
			g_sl.dlssgVsyncSupported.store(state.bIsVsyncSupportAvailable == sl::Boolean::eTrue,
				std::memory_order_release);
			static uint32_t s_lastStatus = UINT32_MAX;
			const uint32_t status = static_cast<uint32_t>(state.status);
			Diagnostics::History::Presents::NoteGenerated(state.numFramesActuallyPresented, status);
			if (std::exchange(s_lastStatus, status) != status) {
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
}

void Streamline::CaptureDLSSGPresentState()
{
	// Queued behind the frame's present: Streamline wants the state read on the thread that presents, and a read during a present races it.
	if (Loaded(FrameGen::Method::kDLSSG) && g_sl.DlssgOn())
		RenderGraphRuntime::Get().QueueOnSubmitThread(ReadPresentState);
}

namespace
{
	/** @brief How a frame generation takes the inputs pass's images: the depth, the motion vectors and the hudless colour. */
	struct InputsSpec
	{
		const char* label;
		sl::ViewportHandle viewport;
		std::array<ImageTag, 3> tags;
		bool evaluates;  // it prepares the frame in the pass, else it reads the tags at the present
	};

	const InputsSpec& InputsOf(FrameGen::Method a_method)
	{
		using enum sl::ResourceLifecycle;
		// Lifecycles that make no copy: the prepare reads the depth and the motion vectors in this list, and the hudless stays as it is until
		// the present. Its viewport is its own, apart from the upscalers' tags and constants.
		static const InputsSpec s_fsr{ "Streamline FSR-FG inputs", sl::ViewportHandle{ 1 },
			{ { { sl::kBufferTypeDepth, eValidUntilEvaluate }, { sl::kBufferTypeMotionVectors, eValidUntilEvaluate }, { sl::kBufferTypeHUDLessColor, eValidUntilPresent, true } } },
			true };
		// Tagged valid only now, so Streamline copies each in the state the pass declares, and DLSS-G reads the copies at the present.
		static const InputsSpec s_dlssg{ "Streamline DLSS-G inputs", g_sl.viewport,
			{ { { sl::kBufferTypeDepth, eOnlyValidNow }, { sl::kBufferTypeMotionVectors, eOnlyValidNow }, { sl::kBufferTypeHUDLessColor, eOnlyValidNow, true } } },
			false };
		return a_method == FrameGen::Method::kDLSSG ? s_dlssg : s_fsr;
	}

	/**
	 * @brief Queues the frame's inputs as the UI stage's pass (UpscalingPasses::QueueFrameGenInputs): the constants
	 * now, then the tags on the pass's own command list when it records. The recording captures by value, so a replayed one records the
	 * same again. Returns why the frame has none, or null.
	 */
	const char* QueueInputs(FrameGen::Method a_method)
	{
		const uint32_t frame = g_sl.renderFrameId.load(std::memory_order_acquire);
		if (g_sl.inputsFrame == frame)
			return nullptr;
		const bool dlssg = a_method == FrameGen::Method::kDLSSG;
		const auto& spec = InputsOf(a_method);
		// Every gameplay frame has its constants, tagged or not. On DLSS-G's viewport an upscaler has set them already, and Streamline wants
		// them once a frame.
		if (!dlssg || g_viewport0ConstantsFrame.load(std::memory_order_acquire) != frame) {
			sl::Constants consts;
			if (!cs_BuildConstants(consts, globals::state->ShouldResetHistory()))
				return "the camera constants are not finite";
			if (const sl::Result result = g_sl.slSetConstants(consts, TokenOf(frame), spec.viewport); result != sl::Result::eOk) {
				logger::error("[Streamline] slSetConstants failed for {} (result {})", spec.label, static_cast<int>(result));
				return "Streamline refused the frame's constants";
			}
			if (dlssg)
				g_viewport0ConstantsFrame.store(frame, std::memory_order_release);
		}
		if (dlssg && !g_sl.dlssgCloneTagsPrimed.load(std::memory_order_acquire))
			return "DLSS-G has not presented with its mode on yet";

		auto record = [&spec, frame, sizes = Streamline::Sizes::Current()](void* a_list, std::span<const RenderGraph::Engine::Native::ExternalImageInfo> a_infos) {
			const auto refuse = [&spec](const char* a_call, sl::Result a_result) {
				// A card or driver that refuses them does so in every frame. Never destroyed: a late recording may use it while the process ends.
				static auto* s_refusals = new Util::ReasonLog("[Streamline] frame generation's inputs are refused", spdlog::level::err);
				s_refusals->Report(fmt::format("{} failed for {} (result {})", a_call, spec.label, static_cast<int>(a_result)));
				g_sl.inputsRefused.store(true, std::memory_order_release);
				return false;
			};
			const auto accept = [] {
				g_sl.inputsRefused.store(false, std::memory_order_release);
				return true;
			};
			const ImageTags tags(a_infos, spec.tags, sizes);
			if (const sl::Result result = tags.Set(TokenOf(frame), spec.viewport, a_list); result != sl::Result::eOk)
				return refuse("slSetTagForFrame", result);
			if (!spec.evaluates)
				return accept();
			const sl::BaseStructure* inputs[] = { &spec.viewport };
			const sl::Result result = g_sl.slEvaluateFeature(sl::kFeatureFSR_G, TokenOf(frame), inputs, static_cast<uint32_t>(std::size(inputs)), static_cast<sl::CommandBuffer*>(a_list));
			return result == sl::Result::eOk || result == sl::Result::eWarnOutOfVRAM ? accept() : refuse("slEvaluateFeature", result);
		};
		if (!UpscalingPasses::Get().QueueFrameGenInputs(spec.label, std::move(record)))
			return "the UI stage's schedule does not hold frame generation's passes yet";
		g_sl.inputsFrame = frame;
		return nullptr;
	}

	/** @brief Why the frame is presented without interpolation, or null. */
	const char* MissingInputs()
	{
		if (g_sl.inputsSkipped)
			return g_sl.inputsSkipped;
		return g_sl.inputsRefused.load(std::memory_order_acquire) ? "Streamline refused the last ones" : nullptr;
	}

	/** @brief DLSS-G passes the frame through when its tags are null. They copy nothing, so they need no command list. */
	void SetNullTags()
	{
		std::array<sl::ResourceTag, 3> tags;
		for (std::size_t i = 0; i < tags.size(); ++i)
			tags[i] = sl::ResourceTag{ nullptr, InputsOf(FrameGen::Method::kDLSSG).tags[i].type, sl::ResourceLifecycle::eOnlyValidNow, nullptr };
		if (const sl::Result result = g_sl.slSetTagForFrame(TokenOf(g_sl.renderFrameId.load(std::memory_order_acquire)), g_sl.viewport, tags.data(),
				static_cast<uint32_t>(tags.size()), nullptr);
			result != sl::Result::eOk)
			logger::error("[Streamline] DLSS-G passthrough tags failed (result {})", static_cast<int>(result));
	}
}

void Streamline::QueueFrameGenInputs()
{
	g_sl.inputsSkipped = QueueInputs(g_loadedGenerator.load(std::memory_order_acquire));
}

Diagnostics::History::Presents::FrameGenInputs Streamline::PresentedInputs() const
{
	return { .method = g_loadedGenerator.load(std::memory_order_acquire), .marker = MarkerFrameId(), .constants = g_viewport0ConstantsFrame.load(std::memory_order_acquire), .inputs = g_sl.inputsFrame, .skipped = MissingInputs() };
}

bool Streamline::CheckFrameGenInputs()
{
	const auto method = g_loadedGenerator.load(std::memory_order_acquire);
	// Not for refused inputs: this frame's may still be recorded, and null tags would replace them.
	if (g_sl.inputsSkipped && method == FrameGen::Method::kDLSSG)
		SetNullTags();
	const char* const skipped = MissingInputs();
	static const char* s_logged = nullptr;
	if (std::exchange(s_logged, skipped) != skipped) {
		if (skipped)
			logger::warn("[Streamline] {} has no inputs, so the frame is presented without interpolation: {}", FrameGen::Name(method), skipped);
		else
			logger::info("[Streamline] {} has its inputs again", FrameGen::Name(method));
	}
	return !skipped;
}

bool Streamline::SetDLSSGMode(DLSSGMode a_mode)
{
	// The options entry point must not be called while DLSS-G is runtime-unloaded.
	if (!Loaded(FrameGen::Method::kDLSSG))
		return false;

	// Clamp the requested multiplier to the reported hardware limit.
	const uint32_t maxFrames = g_sl.dlssgMaxFramesToGenerate.load(std::memory_order_acquire);
	a_mode.numFrames = std::clamp(a_mode.numFrames, 1u, maxFrames > 0u ? maxFrames : UINT32_MAX);

	// Reissue options each frame; cached values only suppress duplicate logging.
	const bool changed = g_sl.dlssgMode != a_mode;

	sl::DLSSGOptions options{};
	options.mode = !a_mode.on      ? sl::DLSSGMode::eOff :
	               a_mode.dynamic  ? sl::DLSSGMode::eDynamic :
	               a_mode.autoMode ? sl::DLSSGMode::eAuto :
	                                 sl::DLSSGMode::eOn;
	options.numFramesToGenerate = a_mode.numFrames;
	if (a_mode.dynamic)
		options.dynamicTargetFrameRate = a_mode.dynamicTargetFps;
	// Retain resources across temporary loading-screen and menu disables.
	options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
	options.mvecDepthWidth = a_mode.sizes.renderWidth;
	options.mvecDepthHeight = a_mode.sizes.renderHeight;
	options.colorWidth = a_mode.sizes.displayWidth;
	options.colorHeight = a_mode.sizes.displayHeight;
	// Streamline copies the inputs into resources of its own before present.
	//
	// eBlockNoClientQueues would avoid the copy, but then the client must wait on DLSSGState::inputsProcessingCompletionFence before it
	// changes a tagged input, which CS does not. It would gain nothing: sl.dlss_g's pacing to the display refresh sets the rendered
	// rate, not the blocked client queue.
	options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
	// The next present takes the options. On its thread and behind the presents already queued, that is this frame's.
	RenderGraphRuntime::Get().QueueOnSubmitThread([options, changed] {
		if (!Loaded(FrameGen::Method::kDLSSG))
			return;
		const bool on = options.mode != sl::DLSSGMode::eOff;
		const sl::Result res = g_sl.slDLSSGSetOptions(g_sl.viewport, options);
		if (res != sl::Result::eOk) {
			// A plugin that refuses its mode off can't be switched on either, and no swap chain change is safe.
			if (!on)
				RenderGraph::Fatal("frame generation", fmt::format("DLSS-G refused its mode off (result {})", static_cast<int>(res)));
			if (changed)
				logger::warn("[Streamline] slDLSSGSetOptions failed (result {})", static_cast<int>(res));
			return;
		}
		if (!on || !g_sl.dlssgPresentsOn)
			g_sl.dlssgCloneTagsPrimed.store(false, std::memory_order_release);
		g_sl.dlssgPresentsOn = on;
	});
	g_sl.dlssgMode = a_mode;
	if (changed)
		logger::info("[Streamline] DLSS-G mode={} ({}) numFrames={} targetFps={} (max {}) render={}x{} display={}x{}", a_mode.on,
			!a_mode.on ? "off" : a_mode.dynamic ? "dynamic" :
							 a_mode.autoMode    ? "auto" :
												  "on",
			a_mode.numFrames, a_mode.dynamicTargetFps, maxFrames,
			a_mode.sizes.renderWidth, a_mode.sizes.renderHeight, a_mode.sizes.displayWidth, a_mode.sizes.displayHeight);
	return true;
}

void Streamline::EnsureDLSSGOptions()
{
	if (!g_sl.dlssgMode && !SetDLSSGMode({ .sizes = Sizes::Current() }))
		RenderGraph::Fatal("frame generation", "DLSS-G is not loaded for a new swap chain");
}

namespace
{
	/**
	 * @brief How far before the middle of two rendered frames FFX shows the generated one: average interval / 2 - variance * varianceFactor
	 * - safetyMarginMs. Its swap chain blocks the next frame until then, so while that wait sets the frame rate, each frame can be at most
	 * twice this distance shorter than the average of the last ten.
	 */
	struct FSRPacing
	{
		float safetyMarginMs;
		float varianceFactor;
	};

	// While a limit holds the rate, the generated frame belongs in the middle: any offset drifts against the display's refresh and drops a
	// frame when it reaches one.
	constexpr FSRPacing kPacingAtLimit{ 0.01f, 0.0f };
	// Otherwise a slow stretch (a load, a heavy view, the game out of focus) would hold the frame rate down for minutes with a margin that
	// small. This is AMD's tuning set A (ffx_api_types.h), which gets back to full speed within a second or two.
	constexpr FSRPacing kPacingFree{ 0.75f, 0.1f };

	/**
	 * @brief The options that change while FSR-FG is loaded. The submission thread writes them between two swap chains, the render thread
	 * only while its frames present into FSR-FG's (Presentation::FrameMethod), so the two never overlap.
	 */
	struct
	{
		bool hdr = false;
		bool atLimit = false;
	} g_fsrOptions;

	sl::Result ApplyFSROptions(bool a_enable)
	{
		const auto& pacing = g_fsrOptions.atLimit ? kPacingAtLimit : kPacingFree;
		sl::FSRFrameGenOptions options{};
		options.enabled = a_enable ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		options.colorBuffersHDR = g_fsrOptions.hdr ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		options.pacingSafetyMarginMs = pacing.safetyMarginMs;
		options.pacingVarianceFactor = pacing.varianceFactor;
		// CS replaces the swap chain itself (Presentation).
		options.hostRecreatesSwapchain = sl::Boolean::eTrue;
		const sl::Result result = g_sl.slFSRFrameGenerationSetOptions(g_sl.viewport, options);
		// A refused pacing update is tried again in each frame, so only a new result is logged.
		static std::atomic<sl::Result> s_last{ sl::Result::eOk };
		if (s_last.exchange(result, std::memory_order_relaxed) != result && result != sl::Result::eOk)
			logger::error("[Streamline] slFSRFrameGenerationSetOptions failed (result {})", static_cast<int>(result));
		return result;
	}
}

void Streamline::UpdateFSRFrameGenPacing(bool a_limiterHoldsRate)
{
	const bool previous = std::exchange(g_fsrOptions.atLimit, a_limiterHoldsRate);
	// Put back when refused, so the next frame tries again.
	if (previous != a_limiterHoldsRate && ApplyFSROptions(true) != sl::Result::eOk)
		g_fsrOptions.atLimit = previous;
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
		// CS records each frame's prepare and its present on the submission thread, in order. A present that found a
		// frame prepared for another one means that order broke.
		if (state.foreignPreparedFrames != 0)
			RenderGraph::Fatal("frame generation", fmt::format("FSR-FG presented {} frame(s) with another frame's prepared inputs; the native submission order broke",
													   state.foreignPreparedFrames));
		static uint32_t s_fsrLastPresented = UINT32_MAX;
		if (const uint32_t prev = std::exchange(s_fsrLastPresented, state.numFramesActuallyPresented); prev != state.numFramesActuallyPresented) {
			if (prev != UINT32_MAX && state.numFramesActuallyPresented < 2u)
				logger::warn("[Streamline] FSR-FG stopped generating: presenting {} (was {}), total presented {}",
					state.numFramesActuallyPresented, prev, state.totalPresentedFrames);
			else
				logger::info("[Streamline] FSR-FG presenting {} frame(s) (was {}), total presented {}",
					state.numFramesActuallyPresented, prev, state.totalPresentedFrames);
		}
	} else {
		static sl::Result s_lastFsrStateRes = sl::Result::eOk;
		if (std::exchange(s_lastFsrStateRes, res) != res)
			logger::warn("[Streamline] slFSRGetFrameGenState failed (result {}) - Post-FG FPS falls back to an estimate",
				static_cast<int>(res));
	}
}

uint64_t Streamline::GetTotalPresentedFrames() const
{
	return g_sl.fsrTotalPresentedFrames.load(std::memory_order_acquire);
}

void Streamline::QueryDLSSGCapabilities()
{
	if (!Loaded(FrameGen::Method::kDLSSG) || g_sl.dlssgMaxFramesToGenerate.load(std::memory_order_acquire) != 0u)
		return;
	// On the thread that presents, like every read of the state (CaptureDLSSGPresentState).
	RenderGraphRuntime::Get().QueueOnSubmitThread([] {
		if (!Loaded(FrameGen::Method::kDLSSG) || g_sl.dlssgMaxFramesToGenerate.load(std::memory_order_acquire) != 0u)
			return;
		sl::DLSSGState state{};
		if (g_sl.slDLSSGGetState(g_sl.viewport, state, nullptr) != sl::Result::eOk || !state.numFramesToGenerateMax)
			return;
		g_sl.dlssgDynamicSupported.store(state.bIsDynamicMFGSupported == sl::Boolean::eTrue, std::memory_order_release);
		g_sl.dlssgMaxFramesToGenerate.store(state.numFramesToGenerateMax, std::memory_order_release);
		logger::info("[Streamline] DLSS-G numFramesToGenerateMax = {} (max {}x multiplier), DynamicMFG supported = {}",
			state.numFramesToGenerateMax, state.numFramesToGenerateMax + 1u, state.bIsDynamicMFGSupported == sl::Boolean::eTrue);
	});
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

bool Streamline::CompleteSwapchainTeardown(FrameGen::Method a_method, bool a_hdr)
{
	using FrameGen::Method;
	// The render thread turned DLSS-G's mode off before it asked for this change (TurnDLSSGOffBeforeSwapchainChange), and its mode
	// fields are not touched here.
	g_sl.dlssgCloneTagsPrimed.store(false, std::memory_order_release);
	g_sl.dlssgPresentsOn = false;
	g_sl.frameGenerationMultiplier.store(1, std::memory_order_release);

	const Method loaded = g_loadedGenerator.load(std::memory_order_acquire);
	const bool leaves = loaded != a_method;
	if (loaded == Method::kFSR) {
		// Off first: DLSS-G does not attach to a swap chain made while they are on.
		if (leaves && ApplyFSROptions(false) != sl::Result::eOk)
			return false;
		if (!g_sl.slFSRFrameGenerationCompleteSwapchainTeardown(leaves))
			return false;
	}
	if (leaves) {
		if (!SetLoaded(loaded, false))
			return false;
		g_loadedGenerator.store(Method::kNone, std::memory_order_release);
		if (!SetLoaded(a_method, true))
			return false;
		g_loadedGenerator.store(a_method, std::memory_order_release);
		logger::info("[Streamline] frame generation plugin: {} (was {})", FrameGen::Name(a_method), FrameGen::Name(loaded));
	}
	// sl.fsr_g wraps the swap chain made while its options are on, with their colour space.
	g_fsrOptions.hdr = a_hdr;
	return a_method != Method::kFSR || ApplyFSROptions(true) == sl::Result::eOk;
}

void Streamline::TurnDLSSGOffBeforeSwapchainChange(bool a_replaced)
{
	// Streamline asks for the mode off before any swap chain change. It is queued behind the presents and before the change.
	if (g_sl.DlssgOn()) {
		if (!SetDLSSGMode({ .sizes = g_sl.dlssgMode->sizes }))
			RenderGraph::Fatal("frame generation", "DLSS-G is not loaded before a swap chain change");
		logger::info("[Streamline] DLSS-G mode off before a swap chain change");
	}
	// A new swap chain gets options of its own (EnsureDLSSGOptions).
	if (a_replaced)
		g_sl.dlssgMode.reset();
}
