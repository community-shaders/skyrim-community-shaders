// The upscalers' evaluates (DLSS, XeSS and FSR), and the frame's camera constants.

#include "StreamlineInternal.h"

#include "Snapshot/CoreFrame.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "../../Globals.h"
#include "../../RenderGraph/Backend.h"
#include "../../RenderGraph/Frame/HistoryReset.h"
#include "../../RenderGraph/FrameClock.h"
#include "../../RenderGraph/Native/Native.h"
#include "../../RenderGraph/RenderGraphRuntime.h"
#include "../../State.h"
#include "../../Utils/Game.h"
#include "../../Utils/Logging.h"
#include "../Upscaling.h"
#include "UpscalingPasses.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <span>
#include <string_view>
#include <utility>

using namespace StreamlineDetail;

namespace
{
	// The history the upscalers keep between their evaluates. Render thread.
	RenderGraph::Frame::HistoryReset g_upscalerHistory;
	// An evaluate was wanted and not recorded, so the history lacks its frame. Any thread.
	std::atomic<bool> g_evaluateMissed{ false };

	/** @brief One evaluate, from its frame's request to its recording. If it goes away unrecorded, the next one starts the history again. */
	struct EvaluateRun
	{
		EvaluateRun() = default;
		~EvaluateRun()
		{
			if (!recorded.load(std::memory_order_acquire))
				g_evaluateMissed.store(true, std::memory_order_release);
		}
		EvaluateRun(const EvaluateRun&) = delete;
		EvaluateRun& operator=(const EvaluateRun&) = delete;

		std::atomic<bool> recorded{ false };
	};

	// The newest frame with a DLSS evaluate, or 0 once its memory's free is queued. Render thread.
	std::uint64_t g_dlssFrame = 0;
	// How many DLSS evaluates were recorded. Written under UpscalingPasses::SdkRecordMutex.
	std::atomic<std::uint64_t> g_dlssRecorded{ 0 };

	enum class SdkKind : std::uint8_t
	{
		DLSS,
		FSR,
		XeSS
	};

	struct SdkUpscaler
	{
		sl::Feature feature;
		const char* name;
	};
	// In SdkKind's order.
	constexpr std::array<SdkUpscaler, 3> kUpscalers{ { { sl::kFeatureDLSS, "DLSS" }, { sl::kFeatureFSR, "FSR" }, { sl::kFeatureXeSS, "XeSS" } } };

	const SdkUpscaler& SdkOf(SdkKind a_kind)
	{
		return kUpscalers[static_cast<std::size_t>(a_kind)];
	}

	/** @brief The SDK's mode for a quality preset. a_modes: native anti-aliasing, then quality to ultra performance. */
	template <class Mode>
	Mode ModeOf(const std::array<Mode, 5>& a_modes, uint32_t a_qualityMode)
	{
		return a_modes[a_qualityMode < a_modes.size() ? a_qualityMode : 1];
	}

	/** @brief What was logged about an upscaler's refused frames. Never destroyed: a late recording may use it while the process ends. */
	Util::ReasonLog& Refusals(SdkKind a_kind)
	{
		constexpr auto logOf = [](SdkKind a_of) {
			return Util::ReasonLog(fmt::format("[Streamline] {}: frames have no newly upscaled picture while this lasts", SdkOf(a_of).name), spdlog::level::err);
		};
		static auto* logs = new std::array<Util::ReasonLog, kUpscalers.size()>{ logOf(SdkKind::DLSS), logOf(SdkKind::FSR), logOf(SdkKind::XeSS) };
		return (*logs)[static_cast<std::size_t>(a_kind)];
	}

	/** @brief A driver or a card that cannot run an upscaler fails in every frame, so each cause is logged once. Returns false. */
	bool Refuse(SdkKind a_kind, std::string_view a_cause)
	{
		Refusals(a_kind).Report(a_cause);
		return false;
	}

	/** @brief Whether a_call was accepted. */
	bool Accepts(SdkKind a_kind, const char* a_call, sl::Result a_result)
	{
		return a_result == sl::Result::eOk || Refuse(a_kind, fmt::format("{} failed (result {})", a_call, static_cast<int>(a_result)));
	}
}

static bool cs_AreFinite(const float* a_values, std::size_t a_count)
{
	return std::all_of(a_values, a_values + a_count, [](float a_value) { return std::isfinite(a_value); });
}

static bool cs_IsFiniteMatrix(const Matrix& a_matrix)
{
	return cs_AreFinite(&a_matrix.m[0][0], 16);
}

namespace StreamlineDetail
{
	bool cs_BuildConstants(sl::Constants& a_consts, bool a_reset)
	{
		const auto sizes = Streamline::Sizes::Current();
		const auto& jitter = globals::features::upscaling.jitter;
		a_consts = {};
		a_consts.cameraAspectRatio = static_cast<float>(sizes.displayWidth) / static_cast<float>(sizes.displayHeight);
		a_consts.cameraFOV = Util::GetVerticalFOVRad();
		a_consts.cameraNear = Snapshot::Core().cameraNear;
		a_consts.cameraFar = Snapshot::Core().cameraFar;

		auto viewMatrix = Snapshot::FrameCamera::Main().GetCameraViewInverse().Transpose();
		auto cameraViewToClip = Snapshot::FrameCamera::Main().GetCameraProjUnjittered().Transpose();

		a_consts.cameraMotionIncluded = sl::Boolean::eTrue;
		a_consts.cameraPinholeOffset = { 0.f, 0.f };
		a_consts.cameraRight = { viewMatrix._11, viewMatrix._12, viewMatrix._13 };
		a_consts.cameraUp = { viewMatrix._21, viewMatrix._22, viewMatrix._23 };
		a_consts.cameraFwd = { viewMatrix._31, viewMatrix._32, viewMatrix._33 };
		const auto cameraPosAdjust = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		a_consts.cameraPos = *reinterpret_cast<const sl::float3*>(&cameraPosAdjust);
		a_consts.cameraViewToClip = *reinterpret_cast<const sl::float4x4*>(&cameraViewToClip);
		a_consts.depthInverted = sl::Boolean::eFalse;

		sl::recalculateCameraMatrices(a_consts);

		// Translate between the current and previous camera-relative origins before reprojection.
		// Streamline applies jitter separately, so both matrices remain unjittered.
		Matrix curVP = Snapshot::FrameCamera::Main().GetCameraViewProjUnjittered().Transpose();
		Matrix prevVP = Snapshot::FrameCamera::Main().GetCameraPreviousViewProjUnjittered().Transpose();
		const auto& posAdj = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		const auto& prevPosAdj = Snapshot::FrameCamera::Main().GetCameraPreviousPosAdjust();
		Matrix camDelta = Matrix::CreateTranslation(posAdj.x - prevPosAdj.x, posAdj.y - prevPosAdj.y, posAdj.z - prevPosAdj.z);
		a_consts.reset = a_reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
		Matrix clipToPrevClip = curVP.Invert() * camDelta * prevVP;
		Matrix prevClipToClip = clipToPrevClip.Invert();

		// Matrix::Invert() yields NaN/inf when the source is singular, which the cached view-projection
		// is on transient frames: a camera cut, a menu, the frame after a load.
		if (!cs_IsFiniteMatrix(clipToPrevClip) || !cs_IsFiniteMatrix(prevClipToClip)) {
			// Identity says "no camera motion this frame". Not a temporal reset: wiping the upscaler's history costs far more
			// (visible shimmer on hair and grass) than one frame of slightly wrong reprojection.
			clipToPrevClip = Matrix::Identity;
			prevClipToClip = Matrix::Identity;
			static uint32_t s_singularCount = 0u;
			static uint32_t s_nextReport = 1u;
			if (++s_singularCount >= s_nextReport) {
				s_nextReport = s_singularCount * 8u;
				logger::warn("[Streamline] singular camera reprojection matrices on {} frame(s) so far", s_singularCount);
			}
		}
		a_consts.clipToPrevClip = *reinterpret_cast<const sl::float4x4*>(&clipToPrevClip);
		a_consts.prevClipToClip = *reinterpret_cast<const sl::float4x4*>(&prevClipToClip);

		a_consts.jitterOffset = { -jitter.x, -jitter.y };
		a_consts.mvecScale = { 1.0f, 1.0f };
		a_consts.motionVectors3D = sl::Boolean::eFalse;
		a_consts.motionVectorsInvalidValue = FLT_MIN;
		a_consts.orthographicProjection = sl::Boolean::eFalse;
		a_consts.motionVectorsDilated = sl::Boolean::eFalse;
		a_consts.motionVectorsJittered = sl::Boolean::eFalse;

		// The reprojection matrices are finite from here on.
		const bool matricesFinite = cs_IsFiniteMatrix(cameraViewToClip);
		const bool basisFinite = cs_AreFinite(&a_consts.cameraRight.x, 3) && cs_AreFinite(&a_consts.cameraUp.x, 3) && cs_AreFinite(&a_consts.cameraFwd.x, 3);
		const bool scalarsFinite = std::isfinite(a_consts.cameraAspectRatio) &&
		                           std::isfinite(a_consts.cameraFOV) &&
		                           std::isfinite(a_consts.cameraNear) &&
		                           std::isfinite(a_consts.cameraFar);
		static bool s_cameraDataInvalid = false;
		if (!matricesFinite || !basisFinite || !scalarsFinite) {
			if (!s_cameraDataInvalid) {
				s_cameraDataInvalid = true;
				logger::warn(
					"[Streamline] skipping evaluate: invalid camera constants "
					"(matrices={} basis={} scalars={} proj=[{},{},{},{},{},{}])",
					matricesFinite, basisFinite, scalarsFinite,
					cameraViewToClip._11, cameraViewToClip._22, cameraViewToClip._33,
					cameraViewToClip._34, cameraViewToClip._43, cameraViewToClip._44);
			}
			return false;
		}
		if (s_cameraDataInvalid) {
			s_cameraDataInvalid = false;
			logger::info("[Streamline] camera constants became valid; evaluations resumed");
		}

		return true;
	}

	static VkImageAspectFlags cs_ImageAspect(VkFormat a_format)
	{
		switch (a_format) {
		case VK_FORMAT_D16_UNORM:
		case VK_FORMAT_X8_D24_UNORM_PACK32:
		case VK_FORMAT_D24_UNORM_S8_UINT:
		case VK_FORMAT_D32_SFLOAT:
		case VK_FORMAT_D16_UNORM_S8_UINT:
		case VK_FORMAT_D32_SFLOAT_S8_UINT:
			return VK_IMAGE_ASPECT_DEPTH_BIT;
		default:
			return VK_IMAGE_ASPECT_COLOR_BIT;
		}
	}

	static void cs_DescribeImage(const RenderGraph::Engine::Native::ExternalImageInfo& a_info, bool a_d3d12, sl::Resource& a_resource, sl::SubresourceRange& a_range)
	{
		if (a_d3d12) {
			a_resource = sl::Resource{ sl::ResourceType::eTex2d, a_info.native, static_cast<uint32_t>(a_info.state) };
			return;
		}
		a_resource = sl::Resource{ sl::ResourceType::eTex2d, a_info.native, nullptr, reinterpret_cast<void*>(a_info.view), static_cast<uint32_t>(a_info.state) };
		a_resource.width = a_info.width;
		a_resource.height = a_info.height;
		a_resource.nativeFormat = a_info.format;
		a_resource.mipLevels = a_info.mips;
		a_resource.arrayLayers = a_info.layers;
		a_resource.usage = a_info.usage;
		a_range.aspectMask = cs_ImageAspect(static_cast<VkFormat>(a_info.format));
		a_range.baseMipLevel = 0;
		a_range.levelCount = a_info.mips;
		a_range.baseArrayLayer = 0;
		a_range.layerCount = a_info.layers;
		a_resource.next = &a_range;
	}

	ImageTags::ImageTags(std::span<const RenderGraph::Engine::Native::ExternalImageInfo> a_infos, std::span<const ImageTag> a_tags, const Streamline::Sizes& a_sizes) :
		count(static_cast<uint32_t>(a_tags.size()))
	{
		const bool d3d12 = RenderGraph::Backend::IsD3D12();
		const sl::Extent render{ 0, 0, a_sizes.renderWidth, a_sizes.renderHeight };
		const sl::Extent display{ 0, 0, a_sizes.displayWidth, a_sizes.displayHeight };
		for (std::size_t i = 0; i < a_tags.size(); ++i) {
			cs_DescribeImage(a_infos[i], d3d12, resources[i], ranges[i]);
			tags[i] = sl::ResourceTag{ &resources[i], a_tags[i].type, a_tags[i].lifecycle, a_tags[i].displaySized ? &display : &render };
		}
	}

	sl::Result ImageTags::Set(const sl::FrameToken& a_token, const sl::ViewportHandle& a_viewport, void* a_list) const
	{
		return g_sl.slSetTagForFrame(a_token, a_viewport, tags.data(), count, static_cast<sl::CommandBuffer*>(a_list));
	}

	/** @brief Sets one evaluate's SDK options. Called right before it records, so a later frame's options never replace this frame's first. */
	using cs_SetOptions = std::function<sl::Result()>;

	/**
	 * @brief The frame's constants now, then the tags and the evaluate in the post stage's pass, on the thread that records it. False when
	 * the frame has no evaluate: kMAIN keeps the render-size image.
	 */
	static bool cs_Evaluate(SdkKind a_kind, uint32_t a_qualityMode, const Streamline::Sizes& a_sizes, cs_SetOptions a_options)
	{
		using RenderGraph::Engine::Native::ExternalImageInfo;
		const uint32_t frame = g_sl.renderFrameId.load(std::memory_order_acquire);
		const auto feature = SdkOf(a_kind).feature;
		// Every way out below without a recorded evaluate lets the run and the order go, so the next evaluate resets instead.
		if (g_evaluateMissed.exchange(false, std::memory_order_acq_rel))
			g_upscalerHistory.Stale();
		const auto run = std::make_shared<EvaluateRun>();
		const auto reset = g_upscalerHistory.Next({ static_cast<uint32_t>(feature), a_qualityMode, a_sizes.displayWidth, a_sizes.displayHeight }, globals::state->HistoryBreaks());
		sl::Constants consts;
		if (!cs_BuildConstants(consts, reset != nullptr))
			return Refuse(a_kind, "the camera's constants are not finite");
		const sl::ViewportHandle viewport = g_sl.viewport;
		if (!Accepts(a_kind, "slSetConstants", g_sl.slSetConstants(consts, TokenOf(frame), viewport)))
			return false;
		g_viewport0ConstantsFrame.store(frame, std::memory_order_release);

		// Runs later, in the evaluate pass's Record: everything it uses is captured by value.
		const auto evaluate = [=](void* a_list, std::span<const ExternalImageInfo> a_infos) {
			if (a_kind == SdkKind::DLSS)
				g_dlssRecorded.fetch_add(1, std::memory_order_relaxed);
			if (!Accepts(a_kind, "setting its options", a_options()))
				return false;
			static constexpr std::array<ImageTag, UpscalingPasses::kEvaluateImages> kTags{ {
				{ sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate },
				{ sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, true },
				{ sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate },
				{ sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate },
				{ sl::kBufferTypeBiasCurrentColorHint, sl::ResourceLifecycle::eValidUntilEvaluate },
				{ sl::kBufferTypeTransparencyHint, sl::ResourceLifecycle::eValidUntilEvaluate },
			} };
			// Only FSR reads the transparency mask, the last tag. DLSS documents its own as unused, and sl.dlss takes that image from an
			// undefined layout on Vulkan, which may discard it.
			const ImageTags tags(a_infos, std::span(kTags).first(a_kind == SdkKind::FSR ? kTags.size() : kTags.size() - 1), a_sizes);
			if (!Accepts(a_kind, "slSetTagForFrame", tags.Set(TokenOf(frame), viewport, a_list)))
				return false;
			const sl::BaseStructure* inputs[] = { &viewport };
			const sl::Result evalRes = g_sl.slEvaluateFeature(feature, TokenOf(frame), inputs, static_cast<uint32_t>(std::size(inputs)), static_cast<sl::CommandBuffer*>(a_list));
			if (evalRes != sl::Result::eWarnOutOfVRAM && !Accepts(a_kind, "slEvaluateFeature", evalRes))
				return false;
			if (const auto refused = Refusals(a_kind).Recovered())
				logger::info("[Streamline] {} works again after {} refused frames", SdkOf(a_kind).name, refused);
			run->recorded.store(true, std::memory_order_release);
			if (reset)
				reset->Served();
			return true;
		};
		UpscalingPasses::Get().QueueEvaluate(fmt::format("Streamline {}", SdkOf(a_kind).name), evaluate);
		if (a_kind == SdkKind::DLSS)
			g_dlssFrame = RenderGraph::FrameClock::BeginFrame();

		static std::array<Streamline::Sizes, kUpscalers.size()> s_logged;
		if (std::exchange(s_logged[static_cast<std::size_t>(a_kind)], a_sizes) != a_sizes)
			logger::info("[Streamline] {} evaluates render={}x{} output={}x{}", SdkOf(a_kind).name, a_sizes.renderWidth, a_sizes.renderHeight, a_sizes.displayWidth,
				a_sizes.displayHeight);
		return true;
	}
}  // namespace StreamlineDetail

void Streamline::NoteWorldWithoutUpscaler()
{
	g_upscalerHistory.Stale();
}

void Streamline::FreeUnusedDLSS(bool a_running)
{
	if (a_running || !g_sl.slFreeResources || !g_dlssFrame || RenderGraph::FrameClock::GpuCompleted() < g_dlssFrame)
		return;
	g_dlssFrame = 0;
	// On the submission thread, which also makes the presents: DLSS-G runs in those, and Streamline frees DLSS's old size there too.
	RenderGraphRuntime::Get().QueueOnSubmitThread([recorded = g_dlssRecorded.load(std::memory_order_relaxed)] {
		ZoneScopedN("CS.Upscaling.FreeDLSS");
		const std::scoped_lock lock(UpscalingPasses::SdkRecordMutex());
		// DLSS was chosen again and recorded an evaluate meanwhile, so the memory is in use.
		if (g_dlssRecorded.load(std::memory_order_relaxed) != recorded)
			return;
		if (const sl::Result result = g_sl.slFreeResources(sl::kFeatureDLSS, g_sl.viewport); result == sl::Result::eOk)
			logger::info("[Streamline] DLSS was switched off and the GPU is done with it: its memory is freed");
		else
			logger::warn("[Streamline] DLSS was switched off, but its memory could not be freed (result {})", static_cast<int>(result));
	});
}

bool Streamline::EvaluateDLSS(uint32_t a_qualityMode, uint32_t a_preset)
{
	if (!initialized || !featureDLSS)
		return false;
	const auto sizes = Sizes::Current();
	// Minimizing the window shrinks the engine's targets to 8x8, which NGX rejects (eErrorNGXFailed).
	if (std::min({ sizes.renderWidth, sizes.renderHeight, sizes.displayWidth, sizes.displayHeight }) < 16u)
		return false;

	sl::DLSSOptions options{};
	options.mode = ModeOf<sl::DLSSMode>({ sl::DLSSMode::eDLAA, sl::DLSSMode::eMaxQuality, sl::DLSSMode::eBalanced,
											sl::DLSSMode::eMaxPerformance, sl::DLSSMode::eUltraPerformance },
		a_qualityMode);
	options.outputWidth = sizes.displayWidth;
	options.outputHeight = sizes.displayHeight;
	// The scene chain is always FP16 HDR.
	options.colorBuffersHDR = sl::Boolean::eTrue;
	options.useAutoExposure = sl::Boolean::eTrue;
	options.preExposure = globals::state->preExposure;

	const auto setPresets = [&](sl::DLSSPreset a_native, sl::DLSSPreset a_upscaled, sl::DLSSPreset a_ultraPerformance) {
		options.dlaaPreset = a_native;
		options.ultraQualityPreset = a_native;
		options.qualityPreset = a_upscaled;
		options.balancedPreset = a_upscaled;
		options.performancePreset = a_upscaled;
		options.ultraPerformancePreset = a_ultraPerformance;
	};
	// The menu's model preset (Upscaling::Settings::presetDLSS) for every quality mode, or for its Default the recommended ones for
	// the detected NVIDIA architecture. sl.dlss makes its feature again when a preset changes.
	constexpr std::array kChosenPresets{ sl::DLSSPreset::ePresetJ, sl::DLSSPreset::ePresetK, sl::DLSSPreset::ePresetL, sl::DLSSPreset::ePresetM };
	if (a_preset >= 1 && a_preset <= kChosenPresets.size()) {
		const auto preset = kChosenPresets[a_preset - 1];
		setPresets(preset, preset, preset);
	} else if (isRTXBelow40Series) {
		setPresets(sl::DLSSPreset::ePresetJ, sl::DLSSPreset::ePresetJ, sl::DLSSPreset::ePresetM);
	} else if (isNvidiaGPU) {
		setPresets(sl::DLSSPreset::ePresetJ, sl::DLSSPreset::ePresetM, sl::DLSSPreset::ePresetL);
	}

	static uint32_t s_loggedPreset = UINT32_MAX;
	if (std::exchange(s_loggedPreset, a_preset) != a_preset)
		logger::info("[Streamline] DLSS presets set (mode {}, setting {}): quality={} (RTX40+={} below40={})",
			static_cast<int>(options.mode), a_preset, static_cast<int>(options.qualityPreset),
			isNvidiaGPU && !isRTXBelow40Series, isRTXBelow40Series);

	return cs_Evaluate(SdkKind::DLSS, a_qualityMode, sizes, [options] { return g_sl.slDLSSSetOptions(g_sl.viewport, options); });
}

bool Streamline::EvaluateXeSS(uint32_t a_qualityMode)
{
	if (!initialized || !featureXeSS)
		return false;

	const auto sizes = Sizes::Current();
	sl::XeSSOptions options{};
	options.mode = ModeOf<sl::XeSSMode>({ sl::XeSSMode::eNativeAA, sl::XeSSMode::eQuality, sl::XeSSMode::eBalanced,
											sl::XeSSMode::ePerformance, sl::XeSSMode::eUltraPerformance },
		a_qualityMode);
	options.outputWidth = sizes.displayWidth;
	options.outputHeight = sizes.displayHeight;
	options.colorBuffersHDR = sl::Boolean::eTrue;
	// The input color is pre-exposed. The plugin gives XeSS its inverse as the exposure multiplier, as Intel's guide asks.
	options.preExposure = globals::state->preExposure;
	return cs_Evaluate(SdkKind::XeSS, a_qualityMode, sizes, [options] { return g_sl.slXeSSSetOptions(g_sl.viewport, options); });
}

bool Streamline::EvaluateFSR(uint32_t a_qualityMode, float a_sharpness)
{
	if (!initialized || !featureFSR)
		return false;

	const auto sizes = Sizes::Current();
	sl::FSROptions options{};
	options.mode = ModeOf<sl::FSRMode>({ sl::FSRMode::eNativeAA, sl::FSRMode::eMaxQuality, sl::FSRMode::eBalanced,
										   sl::FSRMode::eMaxPerformance, sl::FSRMode::eUltraPerformance },
		a_qualityMode);
	options.outputWidth = sizes.displayWidth;
	options.outputHeight = sizes.displayHeight;
	options.sharpness = a_sharpness;
	options.colorBuffersHDR = sl::Boolean::eTrue;
	options.preExposure = globals::state->preExposure;
	return cs_Evaluate(SdkKind::FSR, a_qualityMode, sizes, [options] { return g_sl.slFSRSetOptions(g_sl.viewport, options); });
}
