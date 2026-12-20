#pragma once

// Declarations shared by Streamline's source files: the resolved Streamline entry points and frame state (g_sl), the frame
// generation load flags, and the helpers that more than one file calls. Each helper is defined in the file its comment names.
// Only Streamline's own .cpp files include this header.

#include "DXVKInterop.h"
#include "Streamline.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>

#define NV_WINDOWS
#pragma warning(push)
#pragma warning(disable: 4471 5103)
#include <sl.h>
#include <sl_consts.h>
#include <sl_core_api.h>
#include <sl_device_wrappers.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_fsr.h>
#include <sl_fsr_g.h>
#include <sl_xess.h>
#include <sl_matrix_helpers.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_version.h>
#pragma warning(pop)

namespace StreamlineDetail
{
	struct SLState
	{
		HMODULE interposer = nullptr;

		PFun_slInit* slInit = nullptr;
		PFun_slIsFeatureSupported* slIsFeatureSupported = nullptr;
		PFun_slGetNewFrameToken* slGetNewFrameToken = nullptr;
		PFun_slSetTagForFrame* slSetTagForFrame = nullptr;
		PFun_slSetConstants* slSetConstants = nullptr;
		PFun_slEvaluateFeature* slEvaluateFeature = nullptr;
		PFun_slGetFeatureFunction* slGetFeatureFunction = nullptr;
		PFun_slSetFeatureLoaded* slSetFeatureLoaded = nullptr;

		PFun_slDLSSGetOptimalSettings* slDLSSGetOptimalSettings = nullptr;
		PFun_slDLSSSetOptions* slDLSSSetOptions = nullptr;
		PFun_slReflexSetOptions* slReflexSetOptions = nullptr;
		PFun_slReflexSleep* slReflexSleep = nullptr;
		PFun_slReflexGetState* slReflexGetState = nullptr;
		PFun_slPCLSetMarker* slPCLSetMarker = nullptr;
		PFun_slDLSSGSetOptions* slDLSSGSetOptions = nullptr;
		PFun_slDLSSGGetState* slDLSSGGetState = nullptr;
		PFun_slFSRSetOptions* slFSRSetOptions = nullptr;
		PFun_slFSRFrameGenerationSetOptions* slFSRFrameGenerationSetOptions = nullptr;
		PFun_slFSRGetFrameGenState* slFSRGetFrameGenState = nullptr;
		PFun_slFSRFrameGenerationDiscardPreparedFrame* slFSRFrameGenerationDiscardPreparedFrame = nullptr;
		PFun_slFSRFrameGenerationOwnsSwapchain* slFSRFrameGenerationOwnsSwapchain = nullptr;
		PFun_slFSRFrameGenerationCompleteSwapchainTeardown* slFSRFrameGenerationCompleteSwapchainTeardown = nullptr;
		PFun_slXeSSSetOptions* slXeSSSetOptions = nullptr;

		sl::ViewportHandle viewport{ 0 };

		// The render frame's Streamline frame id: its render identity (Snapshot::Render().frame). Tags, constants and the
		// render-thread PCL markers use it. See Streamline::BeginRenderFrame.
		std::atomic<uint32_t> renderFrameId = { 0 };
		// The simulation frame ids of the newest game updates, by update (snapshot id). The game thread writes them at its input poll
		// (SimFrameId); the render frame that first renders an update's snapshot reads its id (BeginRenderFrame).
		static constexpr std::size_t kSimFrames = 16;
		std::array<std::atomic<std::uint64_t>, kSimFrames> simFrameUpdate{};
		std::array<std::atomic<uint32_t>, kSimFrames> simFrameId{};
		// Native's render thread: the frame id its Reflex sleep used, taken by the render frame that follows (0: none).
		std::atomic<uint32_t> sleptRenderFrameId = { 0 };
		// Reflex sleeps each frame: low-latency mode or a frame limit is set (UpdateReflex).
		std::atomic<bool> reflexSleeps = { false };
		// PCL markers only feed Reflex and DLSS-G latency. With neither active, emitting them is pure
		// per-frame cross-DLL overhead -- 7 slGetNewFrameToken+slPCLSetMarker pairs per frame on a path
		// the D3D11 branch does not have at all. Streamline is now always initialised for in-game
		// switching, so this has to be gated on use rather than on initialisation.
		std::atomic<bool> latencyMarkersNeeded = { false };
		// Frame generation also needs them for sl.common to recycle its input copies, and sl.common goes on making those once a
		// plugin has asked for the tags, after the plugin is unloaded too. So they stay on from the first load (2.4 GB of copies otherwise).
		std::atomic<bool> frameGenerationHasLoaded = { false };

		bool reflexCacheValid = false;
		sl::ReflexMode reflexCachedMode = sl::ReflexMode::eOff;
		uint32_t reflexCachedFrameLimitUs = 0;

		bool dlssgModeCached = false;
		bool dlssgModeOn = false;
		uint32_t dlssgCachedDisplayW = 0, dlssgCachedDisplayH = 0;
		uint32_t dlssgCachedNumFrames = 0;
		bool dlssgCachedAuto = false;
		bool dlssgCachedDynamic = false;
		float dlssgCachedDynamicFps = 0.0f;
		std::atomic<uint32_t> dlssgMaxFramesToGenerate = 0;
		std::atomic<bool> dlssgDynamicSupported = false;
		// SL-VSYNC-011 in the Streamline sample: DLSS-G reports whether vsync is usable while it is
		// generating, and the sample disables its VSync checkbox and forces the setting off when it
		// is not. Latched from DLSSGState every query.
		std::atomic<bool> dlssgVsyncSupported{ false };
		std::atomic<uint32_t> frameGenerationMultiplier = 1;
		// Running total of frames the FSR-FG swapchain has presented (real + generated). Differenced
		// over time this is the true post-FG frame rate; the per-present multiplier above reads 1 on
		// any present that had no prepared frame, so sampling it reports an un-doubled value.
		std::atomic<uint64_t> fsrTotalPresentedFrames = 0;

		// Present requires either a valid or passthrough tag every frame.
		bool dlssgTaggedThisFrame = false;
		std::atomic<bool> dlssgCloneTagsPrimed{ false };

		// Whether the render pass prepared an interpolation frame for FSR-FG this present.
		// Written from the render thread in EvaluateFSRFrameGen and read at present, so it is
		// atomic rather than a plain bool like the DLSS-G flag above.
		std::atomic<bool> fsrfgPreparedThisFrame{ false };
		// Why the frame prepared nothing for FSR-FG, for the log line when the inputs stop. Static strings only.
		std::atomic<const char*> fsrfgSkipReason{ nullptr };

	};

	inline SLState g_sl;

	// Feature load changes are applied only while the swapchain is torn down.
	inline std::atomic<bool> g_dlssgDesiredLoaded{ false };
	inline std::atomic<bool> g_dlssgCurrentlyLoaded{ false };
	inline std::atomic<bool> g_fsrfgDesiredLoaded{ false };
	inline std::atomic<bool> g_fsrfgCurrentlyLoaded{ false };
	inline std::atomic<bool> g_fsrfgOwnsPresent{ false };

	// The last frame whose common constants were set on viewport 0. DLSS-G reads them, and Streamline wants them once a frame.
	inline std::atomic<uint32_t> g_viewport0ConstantsFrame{ UINT32_MAX };

	// Streamline.cpp

	/** @brief A Streamline frame token for a_frameId, or null when Streamline gives none. */
	sl::FrameToken* TokenForFrame(uint32_t a_frameId);
	/** @brief The token of the current render frame (g_sl.renderFrameId). */
	sl::FrameToken* RenderFrameToken();

	// StreamlineReflex.cpp

	/** @brief The simulation frame id a_update took, or 0 when it took none. */
	uint32_t SimFrameIdOf(std::uint64_t a_update);

	// StreamlineUpscalers.cpp

	/** @brief Fills the frame's Streamline constants from the camera. False when the camera data is not finite. */
	bool cs_BuildConstants(sl::Constants& a_consts, uint32_t a_outputWidth, uint32_t a_outputHeight,
		float a_jitterX, float a_jitterY);

	/**
	 * @brief Sets one evaluate's SDK options (mode, output size, pre-exposure), built from its frame's values. Called right before the
	 * evaluate records, so a later frame's options never replace this frame's first.
	 */
	using cs_SetOptions = std::function<sl::Result()>;

	/** @brief Queues an evaluate as the post stage's pass (ORGUpscaling::QueueEvaluate). */
	sl::Result cs_EvaluateFeatureAsPass(sl::Feature a_feature, const sl::ViewportHandle& a_viewport,
		ID3D11Resource* a_colorIn, ID3D11Resource* a_colorOut, ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
		uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_outputWidth, uint32_t a_outputHeight,
		float a_jitterX, float a_jitterY, ID3D11Resource* a_hudlessColor, bool* a_outputReady, bool* a_skipped, cs_SetOptions a_options);

	// StreamlineInterop.cpp

	/** @brief The image aspect a view of a_format uses: depth for depth formats, else colour. */
	VkImageAspectFlags cs_ImageAspect(VkFormat a_format);
	/** @brief Wraps a D3D11 resource's DXVK image as an sl::Resource with its own image view. */
	bool cs_WrapInteropImage(DXVKInterop* a_dxvk, VkDevice a_device, PFN_vkCreateImageView a_createView,
		ID3D11Resource* a_res, sl::Resource& a_out, sl::SubresourceRange& a_subresource,
		VkImageView& a_outView);
	/** @brief Destroys the image views cs_WrapInteropImage made. */
	bool cs_DestroyViews(DXVKInterop* a_dxvk, VkDevice a_device,
		PFN_vkDestroyImageView a_destroyImageView, VkImageView* a_views, uint32_t a_count,
		ID3D11Resource* const* a_resources = nullptr,
		uint32_t a_resourceCount = 0);
	/** @brief Tags present-time resources on an interop command buffer and submits it. */
	bool cs_SubmitPresentTags(DXVKInterop* a_dxvk, sl::FrameToken& a_token,
		const sl::ViewportHandle& a_viewport, const sl::ResourceTag* a_tags, uint32_t a_tagCount,
		const VkImageView* a_views, uint32_t a_viewCount,
		ID3D11Resource* const* a_resources, uint32_t a_resourceCount, sl::Result& a_tagResult);
	/** @brief Discards FSR-FG's prepared frame on a_viewport. */
	sl::Result cs_DiscardFSRFrameGenerationPreparedFrame(const sl::ViewportHandle& a_viewport);
	/** @brief Sets a frame's constants, tags and evaluate: the post stage's pass, or the interop ring without the graph. */
	sl::Result cs_EvaluateFeatureCore(sl::Feature a_feature, const sl::ViewportHandle& a_viewport,
		ID3D11Resource* a_colorIn, ID3D11Resource* a_colorOut, ID3D11Resource* a_depth, ID3D11Resource* a_motionVectors,
		uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_outputWidth, uint32_t a_outputHeight,
		float a_jitterX, float a_jitterY, ID3D11Resource* a_hudlessColor = nullptr,
		bool* a_outputReady = nullptr, bool* a_skipped = nullptr, const cs_SetOptions& a_options = {});
}  // namespace StreamlineDetail
