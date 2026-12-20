// The upscalers' evaluates (DLSS, XeSS and FSR): their SDK options, the frame's camera constants, and the evaluate as the post
// stage's pass. The interop ring that evaluates without the graph is in StreamlineInterop.cpp.

#include "StreamlineInternal.h"

#include "Snapshot/CoreFrame.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "../../Globals.h"
#include "../../RenderGraph/Backend.h"
#include "../../RenderGraph/Native/Native.h"
#include "../../State.h"
#include "../../Utils/Game.h"
#include "FidelityFXD3D11.h"
#include "ORGUpscaling.h"

#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <span>

using namespace StreamlineDetail;

// Returns false until the engine camera matrices are finite and invertible.
static bool cs_IsFiniteMatrix(const Matrix& a_matrix)
{
	return std::isfinite(a_matrix._11) && std::isfinite(a_matrix._12) &&
	       std::isfinite(a_matrix._13) && std::isfinite(a_matrix._14) &&
	       std::isfinite(a_matrix._21) && std::isfinite(a_matrix._22) &&
	       std::isfinite(a_matrix._23) && std::isfinite(a_matrix._24) &&
	       std::isfinite(a_matrix._31) && std::isfinite(a_matrix._32) &&
	       std::isfinite(a_matrix._33) && std::isfinite(a_matrix._34) &&
	       std::isfinite(a_matrix._41) && std::isfinite(a_matrix._42) &&
	       std::isfinite(a_matrix._43) && std::isfinite(a_matrix._44);
}

namespace StreamlineDetail
{
bool cs_BuildConstants(sl::Constants& a_consts, uint32_t a_outputWidth, uint32_t a_outputHeight,
	float a_jitterX, float a_jitterY)
{
	a_consts = {};
	a_consts.cameraAspectRatio = static_cast<float>(a_outputWidth) / static_cast<float>(a_outputHeight);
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
	// A camera cut or load (State::RequestHistoryReset, upstream #2354) resets the history.
	a_consts.reset = globals::state->ShouldResetHistory() ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	Matrix clipToPrevClip = curVP.Invert() * camDelta * prevVP;
	Matrix prevClipToClip = clipToPrevClip.Invert();

	// Matrix::Invert() yields NaN/inf when the source is singular, which the cached view-projection
	// is on transient frames -- a camera cut, a menu, the frame after a load. Feeding Streamline
	// valid constants every frame matters more than describing the motion of a frame whose
	// matrices do not exist yet, so substitute identity below rather than skipping the evaluate.
	const bool reprojectionFinite = cs_IsFiniteMatrix(clipToPrevClip) && cs_IsFiniteMatrix(prevClipToClip);
	if (!reprojectionFinite) {
		// Substitute identity -- "no camera motion this frame" -- rather than feeding Streamline NaN.
		// Deliberately NOT a temporal reset: a reset wipes the upscaler's history, and doing that on
		// a transient frame costs far more (visible shimmer on hair and grass, which carry the most
		// high-frequency detail) than one frame of slightly wrong reprojection.
		clipToPrevClip = Matrix::Identity;
		prevClipToClip = Matrix::Identity;
		{
			static uint32_t s_singularCount = 0u;
			static uint32_t s_nextReport = 1u;
			if (++s_singularCount >= s_nextReport) {
				s_nextReport = s_singularCount * 8u;
				logger::warn("[Streamline] singular camera reprojection matrices on {} frame(s) so far", s_singularCount);
			}
		}
	}
	a_consts.clipToPrevClip = *reinterpret_cast<const sl::float4x4*>(&clipToPrevClip);
	a_consts.prevClipToClip = *reinterpret_cast<const sl::float4x4*>(&prevClipToClip);

	a_consts.jitterOffset = { -a_jitterX, -a_jitterY };
	a_consts.mvecScale = { 1.0f, 1.0f };
	a_consts.motionVectors3D = sl::Boolean::eFalse;
	a_consts.motionVectorsInvalidValue = FLT_MIN;
	a_consts.orthographicProjection = sl::Boolean::eFalse;
	a_consts.motionVectorsDilated = sl::Boolean::eFalse;
	a_consts.motionVectorsJittered = sl::Boolean::eFalse;

	// Reject singular engine matrices before passing constants to Streamline.
	const bool matricesFinite = cs_IsFiniteMatrix(cameraViewToClip) &&
	                            cs_IsFiniteMatrix(clipToPrevClip) &&
	                            cs_IsFiniteMatrix(prevClipToClip);
	const bool basisFinite = std::isfinite(a_consts.cameraRight.x) &&
	                         std::isfinite(a_consts.cameraRight.y) &&
	                         std::isfinite(a_consts.cameraRight.z) &&
	                         std::isfinite(a_consts.cameraUp.x) &&
	                         std::isfinite(a_consts.cameraUp.y) &&
	                         std::isfinite(a_consts.cameraUp.z) &&
	                         std::isfinite(a_consts.cameraFwd.x) &&
	                         std::isfinite(a_consts.cameraFwd.y) &&
	                         std::isfinite(a_consts.cameraFwd.z);
	const bool scalarsFinite = std::isfinite(a_consts.cameraAspectRatio) &&
	                           std::isfinite(a_consts.cameraFOV) &&
	                           std::isfinite(a_consts.cameraNear) &&
	                           std::isfinite(a_consts.cameraFar);
	static bool s_cameraDataInvalid = false;
	if (!matricesFinite || !basisFinite || !scalarsFinite) {
		if (!s_cameraDataInvalid) {
			s_cameraDataInvalid = true;
			logger::warn("[Streamline] skipping evaluate: invalid camera constants "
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
}  // namespace StreamlineDetail

namespace StreamlineDetail
{
/**
 * @brief The evaluate as the post stage's pass (native mode, and guest mode since the post stage runs there): the frame's constants
 * now, then the tags and the evaluate as the evaluate pass at the Upscale anchor (ORGUpscaling::QueueEvaluate), which records them on
 * its own command list in the post stage, on the thread that records it (in guest, DXVK's command buffer inside the stage's block). The
 * images are the pass's: kMAIN in, kMAIN's depth and the motion vectors, each in the common state, and out native mode's display colour
 * or guest mode's upscaled texture, which the same anchor's next pass copies into kMAIN. The result is known only when the pass
 * records: an evaluate the SDK refuses is logged there, and this frame's output is the previous one.
 */
sl::Result cs_EvaluateFeatureAsPass(sl::Feature a_feature, const sl::ViewportHandle& a_viewport,
	ID3D11Resource* a_colorIn, ID3D11Resource* a_colorOut, ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_outputWidth, uint32_t a_outputHeight,
	float a_jitterX, float a_jitterY, ID3D11Resource* a_hudlessColor, bool* a_outputReady, bool* a_skipped, cs_SetOptions a_options)
{
	using RenderGraph::Engine::Native::ExternalImageInfo;
	// A skipped evaluate leaves the frame without an upscaled image: kMAIN keeps the render-size one. Each is logged, up to a bound.
	const auto skip = [&](const char* a_why) {
		static std::atomic<std::uint32_t> s_logged{ 0 };
		if (s_logged.fetch_add(1, std::memory_order_relaxed) < 64)
			logger::warn("[Streamline] render frame {} (Streamline frame {}): the evaluate is skipped: {}", Snapshot::Render().frame,
				g_sl.renderFrameId.load(std::memory_order_acquire), a_why);
		if (a_skipped)
			*a_skipped = true;
		return sl::Result::eOk;
	};
	sl::FrameToken* token = RenderFrameToken();
	if (!token)
		return skip("no frame token for the render frame's id");
	static uint32_t s_evalFrameByVp[2] = { UINT32_MAX, UINT32_MAX };
	const uint32_t vpId = a_viewport;
	const uint32_t frame = g_sl.renderFrameId.load(std::memory_order_acquire);
	if (vpId < 2 && s_evalFrameByVp[vpId] == frame)
		return skip("the viewport already evaluated this frame id");
	// The pass's images are kMAIN, the output, kMAIN's depth and the motion vectors: the only evaluate the post stage makes.
	if (!a_colorIn || !a_colorOut || !a_depth || !a_motionVectors || a_hudlessColor) {
		static std::once_flag logged;
		std::call_once(logged, [] { logger::error("[Streamline] the evaluate pass takes only colour, depth and motion vectors without a hudless colour; skipped (logged once)"); });
		return skip("missing images");
	}
	sl::Constants consts;
	if (!cs_BuildConstants(consts, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY))
		return skip("the constants could not be built");
	if (const sl::Result constantsRes = g_sl.slSetConstants(consts, *token, a_viewport); constantsRes != sl::Result::eOk) {
		logger::error("[Streamline] slSetConstants failed for viewport {} (result {})", vpId, static_cast<int>(constantsRes));
		return constantsRes;
	}
	if (vpId == 0)
		g_viewport0ConstantsFrame.store(frame, std::memory_order_release);

	const bool d3d12 = RenderGraph::Backend::IsD3D12();
	const sl::ViewportHandle viewport = a_viewport;
	const char* label = a_feature == sl::kFeatureDLSS ? "Streamline DLSS" : a_feature == sl::kFeatureXeSS ? "Streamline XeSS" : "Streamline FSR";
	// Runs later, in the evaluate pass's Record: everything it uses is captured by value. The token stays valid: Streamline keeps a
	// ring of them, and the pass records within the frames in flight. The options too are this frame's, set where it records.
	auto record = [=](void* a_list, std::span<const ExternalImageInfo> a_infos) {
		if (a_options) {
			if (const sl::Result optionsRes = a_options(); optionsRes != sl::Result::eOk) {
				logger::error("[Streamline] the options of feature {} viewport {} failed (result {})", static_cast<uint32_t>(a_feature), static_cast<uint32_t>(viewport),
					static_cast<int>(optionsRes));
				return false;
			}
		}
		std::array<sl::Resource, 4> resources{};
		std::array<sl::SubresourceRange, 4> ranges{};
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
		std::array<sl::ResourceTag, 4> tags{
			sl::ResourceTag{ &resources[0], sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
			sl::ResourceTag{ &resources[1], sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &outputExtent },
			sl::ResourceTag{ &resources[2], sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
			sl::ResourceTag{ &resources[3], sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent }
		};
		auto* commandBuffer = static_cast<sl::CommandBuffer*>(a_list);
		if (const sl::Result tagRes = g_sl.slSetTagForFrame(*token, viewport, tags.data(), static_cast<uint32_t>(tags.size()), commandBuffer); tagRes != sl::Result::eOk) {
			logger::error("[Streamline] slSetTagForFrame failed for feature {} viewport {} (result {})", static_cast<uint32_t>(a_feature), static_cast<uint32_t>(viewport),
				static_cast<int>(tagRes));
			return false;
		}
		const sl::BaseStructure* inputs[] = { &viewport };
		const sl::Result evalRes = g_sl.slEvaluateFeature(a_feature, *token, inputs, static_cast<uint32_t>(std::size(inputs)), commandBuffer);
		if (evalRes != sl::Result::eOk && evalRes != sl::Result::eWarnOutOfVRAM) {
			logger::error("[Streamline] slEvaluateFeature failed for feature {} viewport {} (result {})", static_cast<uint32_t>(a_feature), static_cast<uint32_t>(viewport),
				static_cast<int>(evalRes));
			return false;
		}
		return true;
	};
	if (!ORGUpscaling::Get().QueueEvaluate(label, std::move(record))) {
		static std::once_flag logged;
		std::call_once(logged, [label] { logger::error("[Streamline] {}: the evaluate pass cannot run (Upscaling's graph path or its inputs are missing); skipped (logged once)", label); });
		return sl::Result::eErrorNotInitialized;
	}
	if (a_outputReady)
		*a_outputReady = true;
	if (vpId < 2)
		s_evalFrameByVp[vpId] = frame;
	return sl::Result::eOk;
}
}  // namespace StreamlineDetail

static Streamline::EvaluationResult cs_ClassifyEvaluation(
	sl::Result a_result, bool a_outputReady, bool a_skipped)
{
	if (a_result != sl::Result::eOk)
		return Streamline::EvaluationResult::kFailed;
	if (a_outputReady)
		return Streamline::EvaluationResult::kReady;
	return a_skipped ? Streamline::EvaluationResult::kSkipped : Streamline::EvaluationResult::kFailed;
}

Streamline::EvaluationResult Streamline::EvaluateDLSS(ID3D11Resource* a_colorIn, ID3D11Resource* a_colorOut,
	ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	uint32_t a_renderWidth, uint32_t a_renderHeight,
	uint32_t a_outputWidth, uint32_t a_outputHeight,
	uint32_t a_qualityMode,
	float a_jitterX, float a_jitterY)
{
	bool outputReady = false;
	bool evaluationSkipped = false;
	EvaluationResult result = EvaluationResult::kFailed;
	if (!initialized || !featureDLSS)
		return result;
	if (!a_colorIn || !a_colorOut || !a_depth || !a_motionVectors)
		return result;
	// Minimizing the window shrinks the engine's targets to 8x8, which NGX rejects (eErrorNGXFailed).
	if (std::min({ a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight }) < 16u)
		return EvaluationResult::kSkipped;

	auto* dxvk = DXVKInterop::GetSingleton();
	if (!native && !d3d11 && !dxvk->CommandResourcesReady())
		return result;

	sl::DLSSMode dlssMode = sl::DLSSMode::eMaxQuality;
	switch (a_qualityMode) {
	case 0:
		dlssMode = sl::DLSSMode::eDLAA;
		break;
	case 1:
		dlssMode = sl::DLSSMode::eMaxQuality;
		break;
	case 2:
		dlssMode = sl::DLSSMode::eBalanced;
		break;
	case 3:
		dlssMode = sl::DLSSMode::eMaxPerformance;
		break;
	case 4:
		dlssMode = sl::DLSSMode::eUltraPerformance;
		break;
	default:
		dlssMode = sl::DLSSMode::eMaxQuality;
		break;
	}

	sl::DLSSOptions options{};
	options.mode = dlssMode;
	options.outputWidth = a_outputWidth;
	options.outputHeight = a_outputHeight;
	// The Vulkan scene chain is always FP16 HDR.
	options.colorBuffersHDR = sl::Boolean::eTrue;
	options.useAutoExposure = sl::Boolean::eTrue;
	options.preExposure = globals::state->preExposure;

	// Use the recommended preset for the detected NVIDIA architecture.
	if (isRTXBelow40Series) {
		options.dlaaPreset = sl::DLSSPreset::ePresetJ;
		options.ultraQualityPreset = sl::DLSSPreset::ePresetJ;
		options.qualityPreset = sl::DLSSPreset::ePresetJ;
		options.balancedPreset = sl::DLSSPreset::ePresetJ;
		options.performancePreset = sl::DLSSPreset::ePresetJ;
		options.ultraPerformancePreset = sl::DLSSPreset::ePresetM;
	} else if (isNvidiaGPU) {
		options.dlaaPreset = sl::DLSSPreset::ePresetJ;
		options.ultraQualityPreset = sl::DLSSPreset::ePresetJ;
		options.qualityPreset = sl::DLSSPreset::ePresetM;
		options.balancedPreset = sl::DLSSPreset::ePresetM;
		options.performancePreset = sl::DLSSPreset::ePresetM;
		options.ultraPerformancePreset = sl::DLSSPreset::ePresetL;
	}

	static bool s_loggedPreset = false;
	if (!s_loggedPreset) {
		s_loggedPreset = true;
		logger::info("[Streamline] DLSS presets set (mode {}): quality={} (RTX40+={} below40={})",
			static_cast<int>(dlssMode), static_cast<int>(options.qualityPreset),
			isNvidiaGPU && !isRTXBelow40Series, isRTXBelow40Series);
	}

	// Set where the evaluate records, with this frame's values (the pre-exposure read above, the caller's mode and output size).
	const sl::ViewportHandle viewport = g_sl.viewport;
	const cs_SetOptions setOptions = [viewport, options] { return g_sl.slDLSSSetOptions(viewport, options); };

	const sl::Result evalRes = cs_EvaluateFeatureCore(sl::kFeatureDLSS, g_sl.viewport,
		a_colorIn, a_colorOut, a_depth, a_motionVectors,
		a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY,
		nullptr, &outputReady, &evaluationSkipped, setOptions);
	result = cs_ClassifyEvaluation(evalRes, outputReady, evaluationSkipped);

	static sl::Result s_loggedRes = sl::Result::eErrorNotInitialized;
	static uint32_t s_loggedDims = 0;
	const uint32_t dims = (a_renderWidth << 16) | (a_outputWidth & 0xFFFF);
	if (evalRes != s_loggedRes || dims != s_loggedDims) {
		s_loggedRes = evalRes;
		s_loggedDims = dims;
		logger::info("[Streamline] DLSS evaluate result={} render={}x{} output={}x{}",
			static_cast<int>(evalRes), a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight);
	}
	return result;
}

Streamline::EvaluationResult Streamline::EvaluateXeSS(ID3D11Resource* a_colorIn, ID3D11Resource* a_colorOut,
	ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	uint32_t a_renderWidth, uint32_t a_renderHeight,
	uint32_t a_outputWidth, uint32_t a_outputHeight,
	uint32_t a_qualityMode, float a_sharpness,
	float a_jitterX, float a_jitterY)
{
	bool outputReady = false;
	bool evaluationSkipped = false;
	EvaluationResult result = EvaluationResult::kFailed;
	if (!initialized || !featureXeSS)
		return result;
	if (!a_colorIn || !a_colorOut || !a_depth || !a_motionVectors)
		return result;

	auto* dxvk = DXVKInterop::GetSingleton();
	if (!native && !d3d11 && !dxvk->CommandResourcesReady())
		return result;

	sl::XeSSMode xessMode = sl::XeSSMode::eQuality;
	switch (a_qualityMode) {
	case 0:
		xessMode = sl::XeSSMode::eNativeAA;
		break;
	case 1:
		xessMode = sl::XeSSMode::eQuality;
		break;
	case 2:
		xessMode = sl::XeSSMode::eBalanced;
		break;
	case 3:
		xessMode = sl::XeSSMode::ePerformance;
		break;
	case 4:
		xessMode = sl::XeSSMode::eUltraPerformance;
		break;
	}

	sl::XeSSOptions xessOpts{};
	xessOpts.mode = xessMode;
	xessOpts.outputWidth = a_outputWidth;
	xessOpts.outputHeight = a_outputHeight;
	xessOpts.sharpness = a_sharpness;
	xessOpts.colorBuffersHDR = sl::Boolean::eTrue;
	// The input color is pre-exposed. The plugin gives XeSS its inverse as the exposure multiplier, as Intel's guide asks.
	xessOpts.preExposure = globals::state->preExposure;
	// Set where the evaluate records, with this frame's values, as for DLSS.
	const sl::ViewportHandle viewport = g_sl.viewport;
	const cs_SetOptions setOptions = [viewport, xessOpts] { return g_sl.slXeSSSetOptions(viewport, xessOpts); };

	const sl::Result evalRes = cs_EvaluateFeatureCore(sl::kFeatureXeSS, g_sl.viewport,
		a_colorIn, a_colorOut, a_depth, a_motionVectors,
		a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY,
		nullptr, &outputReady, &evaluationSkipped, setOptions);
	result = cs_ClassifyEvaluation(evalRes, outputReady, evaluationSkipped);

	static sl::Result s_loggedRes = sl::Result::eErrorNotInitialized;
	static uint32_t s_loggedDims = 0;
	const uint32_t dims = (a_renderWidth << 16) | (a_outputWidth & 0xFFFF);
	if (evalRes != s_loggedRes || dims != s_loggedDims) {
		s_loggedRes = evalRes;
		s_loggedDims = dims;
		logger::info("[Streamline] XeSS evaluate result={} render={}x{} output={}x{}",
			static_cast<int>(evalRes), a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight);
	}
	return result;
}

Streamline::EvaluationResult Streamline::EvaluateFSR(ID3D11Resource* a_colorIn, ID3D11Resource* a_colorOut,
	ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
	uint32_t a_renderWidth, uint32_t a_renderHeight,
	uint32_t a_outputWidth, uint32_t a_outputHeight,
	uint32_t a_qualityMode, float a_sharpness,
	float a_jitterX, float a_jitterY)
{
	bool outputReady = false;
	bool evaluationSkipped = false;
	EvaluationResult result = EvaluationResult::kFailed;
	if (!a_colorIn || !a_colorOut || !a_depth || !a_motionVectors)
		return result;
	if (d3d11) {
		if (!featureFSR)
			return result;
		FidelityFXD3D11::Dispatch dispatch;
		dispatch.colorIn = a_colorIn;
		dispatch.colorOut = a_colorOut;
		dispatch.depth = a_depth;
		dispatch.motionVectors = a_motionVectors;
		dispatch.renderWidth = a_renderWidth;
		dispatch.renderHeight = a_renderHeight;
		dispatch.outputWidth = a_outputWidth;
		dispatch.outputHeight = a_outputHeight;
		dispatch.sharpness = a_sharpness;
		dispatch.jitterX = a_jitterX;
		dispatch.jitterY = a_jitterY;
		dispatch.preExposure = globals::state->preExposure;
		dispatch.cameraNear = Snapshot::Core().cameraNear;
		dispatch.cameraFar = Snapshot::Core().cameraFar;
		dispatch.verticalFov = Util::GetVerticalFOVRad();
		dispatch.reset = globals::state->ShouldResetHistory();
		const bool ready = FidelityFXD3D11::Upscale(dispatch);
		static bool s_loggedReady = false;
		if (ready && !s_loggedReady) {
			s_loggedReady = true;
			logger::info("[Streamline] FSR (FidelityFX D3D11) evaluate ok render={}x{} output={}x{}", a_renderWidth, a_renderHeight, a_outputWidth,
				a_outputHeight);
		}
		return ready ? EvaluationResult::kReady : EvaluationResult::kFailed;
	}
	if (!initialized || !featureFSR)
		return result;

	auto* dxvk = DXVKInterop::GetSingleton();
	if (!native && !d3d11 && !dxvk->CommandResourcesReady())
		return result;

	sl::FSRMode fsrMode = sl::FSRMode::eMaxQuality;
	switch (a_qualityMode) {
	case 0:
		fsrMode = sl::FSRMode::eNativeAA;
		break;
	case 1:
		fsrMode = sl::FSRMode::eMaxQuality;
		break;
	case 2:
		fsrMode = sl::FSRMode::eBalanced;
		break;
	case 3:
		fsrMode = sl::FSRMode::eMaxPerformance;
		break;
	case 4:
		fsrMode = sl::FSRMode::eUltraPerformance;
		break;
	}

	sl::FSROptions fsrOpts{};
	fsrOpts.mode = fsrMode;
	fsrOpts.outputWidth = a_outputWidth;
	fsrOpts.outputHeight = a_outputHeight;
	fsrOpts.sharpness = a_sharpness;
	fsrOpts.colorBuffersHDR = sl::Boolean::eTrue;
	fsrOpts.preExposure = globals::state->preExposure;
	// Set where the evaluate records, with this frame's values, as for DLSS.
	const sl::ViewportHandle viewport = g_sl.viewport;
	const cs_SetOptions setOptions = [viewport, fsrOpts] { return g_sl.slFSRSetOptions(viewport, fsrOpts); };

	const sl::Result evalRes = cs_EvaluateFeatureCore(sl::kFeatureFSR, g_sl.viewport,
		a_colorIn, a_colorOut, a_depth, a_motionVectors,
		a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight, a_jitterX, a_jitterY,
		nullptr, &outputReady, &evaluationSkipped, setOptions);
	result = cs_ClassifyEvaluation(evalRes, outputReady, evaluationSkipped);

	static sl::Result s_loggedRes = sl::Result::eErrorNotInitialized;
	static uint32_t s_loggedDims = 0;
	const uint32_t dims = (a_renderWidth << 16) | (a_outputWidth & 0xFFFF);
	if (evalRes != s_loggedRes || dims != s_loggedDims) {
		s_loggedRes = evalRes;
		s_loggedDims = dims;
		logger::info("[Streamline] FSR evaluate result={} render={}x{} output={}x{}",
			static_cast<int>(evalRes), a_renderWidth, a_renderHeight, a_outputWidth, a_outputHeight);
	}
	return result;
}
