#pragma once

// Declarations shared by Streamline's own source files, which alone include it.

#include "Streamline.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <tuple>
#include <volk.h>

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
#include <sl_matrix_helpers.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_version.h>
#include <sl_xess.h>
#pragma warning(pop)

namespace RenderGraph::Engine::Native
{
	struct ExternalImageInfo;
}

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
		PFun_slFreeResources* slFreeResources = nullptr;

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
		PFun_slFSRFrameGenerationCompleteSwapchainTeardown* slFSRFrameGenerationCompleteSwapchainTeardown = nullptr;
		PFun_slXeSSSetOptions* slXeSSSetOptions = nullptr;

		sl::ViewportHandle viewport{ 0 };

		// The render frame's Streamline frame id, for its tags, constants and PCL markers. See Streamline::BeginRenderFrame.
		std::atomic<uint32_t> renderFrameId = { 0 };
		// The simulation frame ids of the newest game updates, by update (snapshot id). The game thread writes them at its input poll
		// (SimFrameId); the render frame that first renders an update's snapshot reads its id (BeginRenderFrame).
		static constexpr std::size_t kSimFrames = 16;
		std::array<std::atomic<std::uint64_t>, kSimFrames> simFrameUpdate{};
		std::array<std::atomic<uint32_t>, kSimFrames> simFrameId{};
		// The render thread: the frame id its Reflex sleep used, taken by the render frame that follows (0: none).
		std::atomic<uint32_t> sleptRenderFrameId = { 0 };
		// Reflex sleeps each frame: it accepted the options wanted now, and they have its low-latency mode or a frame limit (UpdateReflex).
		std::atomic<bool> reflexSleeps = { false };

		// The options Reflex last accepted: mode, frame limit in microseconds, markers.
		std::optional<std::tuple<sl::ReflexMode, uint32_t, bool>> reflexOptions;

		// The mode last asked of DLSS-G for its swap chain. The render thread's alone.
		std::optional<Streamline::DLSSGMode> dlssgMode;
		bool DlssgOn() const { return dlssgMode && dlssgMode->on; }
		// Whether the next present takes DLSS-G's mode on: the options it last accepted. The submission thread's alone.
		bool dlssgPresentsOn = false;
		std::atomic<uint32_t> dlssgMaxFramesToGenerate = 0;
		std::atomic<bool> dlssgDynamicSupported = false;
		// DLSS-G reports whether vsync is usable while it is generating (SL-VSYNC-011 in the Streamline sample).
		std::atomic<bool> dlssgVsyncSupported{ false };
		std::atomic<uint32_t> frameGenerationMultiplier = 1;
		// Running total of frames the FSR-FG swapchain has presented (real + generated). Its difference over time is the true
		// frame rate: the multiplier above reads 1 on any present that had no prepared frame.
		std::atomic<uint64_t> fsrTotalPresentedFrames = 0;

		// DLSS-G presented with its mode on, so it takes real tags.
		std::atomic<bool> dlssgCloneTagsPrimed{ false };

		// Why the frame has no frame generation inputs, or null once they are queued. A string literal. Render thread.
		const char* inputsSkipped = "no frame has begun";
		// Streamline refused the inputs recorded last. Recording is later than the queue, maybe on a worker, so the present may show this a
		// frame late.
		std::atomic<bool> inputsRefused{ false };
		// The last frame whose inputs were queued. Render thread.
		uint32_t inputsFrame = UINT32_MAX;
	};

	inline SLState g_sl;

	// The frame generation plugin that is loaded. It changes only between two swap chains, on the submission thread
	// (CompleteSwapchainTeardown).
	inline std::atomic<FrameGen::Method> g_loadedGenerator{ FrameGen::Method::kNone };

	// The last frame whose common constants were set on viewport 0. DLSS-G reads them, and Streamline wants them once a frame.
	inline std::atomic<uint32_t> g_viewport0ConstantsFrame{ UINT32_MAX };

	// Streamline.cpp

	/**
	 * @brief The Streamline frame token of a_frameId. Ask for it at each call and never keep it: Streamline has six handles, takes the next
	 * one whenever another id is asked for, and so gives an older one a new id. Any thread, once initialized.
	 */
	const sl::FrameToken& TokenOf(uint32_t a_frameId);

	/** @brief Asks a plugin for one of its functions. False when it gives none. */
	template <class F>
	bool cs_FindFunction(sl::Feature a_feature, const char* a_name, F*& a_function)
	{
		g_sl.slGetFeatureFunction(a_feature, a_name, reinterpret_cast<void*&>(a_function));
		return a_function != nullptr;
	}

	// StreamlineReflex.cpp

	/** @brief The simulation frame id a_update took, or 0 when it took none. */
	uint32_t SimFrameIdOf(std::uint64_t a_update);

	// StreamlineFrameGen.cpp

	/** @brief Whether DLSS-G gave all its functions. */
	bool cs_FindDLSSGFunctions();
	/** @brief FSR-FG's counterpart. */
	bool cs_FindFSRFrameGenFunctions();

	// StreamlineUpscalers.cpp

	/**
	 * @brief Fills the frame's Streamline constants from the camera. a_reset: the reader starts its history again. False when the camera
	 * data is not finite.
	 */
	bool cs_BuildConstants(sl::Constants& a_consts, bool a_reset);

	/** @brief What one of a pass's images is to the plugins, how long they may read it, and which of the frame's sizes it has. */
	struct ImageTag
	{
		sl::BufferType type;
		sl::ResourceLifecycle lifecycle;
		bool displaySized = false;
	};

	/** @brief A pass's images as Streamline's tags, a_tags in the pass's order. The tags point into this, so keep it until the evaluate is recorded. */
	class ImageTags
	{
	public:
		ImageTags(std::span<const RenderGraph::Engine::Native::ExternalImageInfo> a_infos, std::span<const ImageTag> a_tags, const Streamline::Sizes& a_sizes);
		ImageTags(const ImageTags&) = delete;
		ImageTags& operator=(const ImageTags&) = delete;

		/** @brief Tags them on a_list, the pass's native command list. */
		sl::Result Set(const sl::FrameToken& a_token, const sl::ViewportHandle& a_viewport, void* a_list) const;

	private:
		static constexpr std::size_t kMost = 6;
		std::array<sl::Resource, kMost> resources{};
		std::array<sl::SubresourceRange, kMost> ranges{};
		std::array<sl::ResourceTag, kMost> tags{};
		uint32_t count = 0;
	};
}  // namespace StreamlineDetail
