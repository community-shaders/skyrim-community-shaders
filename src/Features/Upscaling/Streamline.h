#pragma once

#include "Diagnostics/History/PresentHistory.h"
#include "RenderGraph/Frame/PresentationConfig.h"

#include <cstdint>
#include <d3d11.h>
#include <string>
#include <vector>

// Streamline and community upscalers, on the native device, which BasicRHI creates through Streamline's manual hooking.
class Streamline
{
public:
	static Streamline* GetSingleton();

	/**
	 * @brief Before the native device exists: loads the interposer and initializes Streamline for the adapter the device is made on.
	 * False, logged, when Streamline cannot run; the device is then made without it.
	 */
	bool InitializeForNative(uint64_t a_adapterLuid);

	/**
	 * @brief After the device and before the first swap chain: unloads DLSS-G and FSR-FG, which would otherwise attach to a swap chain
	 * made without a presentation layer. CompleteSwapchainTeardown loads the one a swap chain is made for.
	 */
	void UnloadFrameGenBeforeFirstSwapchain();

	/** @brief The interposer CS loaded (an HMODULE), after InitializeForNative. Null before or without it. */
	[[nodiscard]] void* InterposerModule() const;
	/** @brief The sl::Feature values slInit loaded. */
	[[nodiscard]] const std::vector<uint32_t>& LoadedFeatures() const { return loadedFeatures; }
	/** @brief The plugins' directory (sl.common.dll's), after InitializeForNative. */
	[[nodiscard]] const std::wstring& PluginDirectory() const { return pluginDirectory; }

	/**
	 * @brief Once the native device exists: resolves feature support on its adapter (a_vkPhysicalDevice on Vulkan, else the one a_luid
	 * names). a_mutableDescriptors: the Vulkan device has VK_EXT_mutable_descriptor_type.
	 */
	void SetNativeDevice(void* a_vkPhysicalDevice, bool a_mutableDescriptors, uint64_t a_luid);

	/** @brief Whether feature support is final for this session. */
	[[nodiscard]] bool IsFeatureSupportResolved() const { return deviceSet || unavailable; }
	[[nodiscard]] bool IsUnavailable() const { return unavailable; }
	/** @brief Whether the game runs on a GPU known not to be NVIDIA's, where DLSS, DLSS-G and Reflex are never asked for. */
	[[nodiscard]] bool IsOtherVendorGPU() const { return gpuVendor != 0 && gpuVendor != kVendorNvidia; }
	/** @brief The name of the GPU the game runs on, after InitializeForNative. Empty when it could not be read. */
	[[nodiscard]] const std::string& GpuName() const { return gpuName; }
	[[nodiscard]] bool IsDLSSSupported() const { return featureDLSS; }
	[[nodiscard]] bool IsReflexSupported() const { return featureReflex; }
	[[nodiscard]] bool IsDLSSGSupported() const { return featureDLSSG; }
	[[nodiscard]] bool IsXeSSSupported() const { return featureXeSS; }
	/** @brief True when XeSS would use its XMX path (Intel Arc) rather than the softer DP4a fallback. */
	[[nodiscard]] bool IsXeSSHardwareAccelerated() const { return featureXeSS && isIntelGPU; }
	[[nodiscard]] bool IsFSRSupported() const { return featureFSR; }
	[[nodiscard]] bool IsFSRFGSupported() const { return featureFSRFG; }
	/** @brief Whether FSR frame generation was left out because the graphics driver offers too few graphics queues for it. */
	[[nodiscard]] bool FSRFGLacksQueues() const { return fsrfgLacksQueues; }

	/** @brief The sizes of the frame's textures, in pixels. */
	struct Sizes
	{
		uint32_t renderWidth = 0;
		uint32_t renderHeight = 0;
		uint32_t displayWidth = 0;
		uint32_t displayHeight = 0;

		/** @brief The adopted revision's. Render thread. */
		static Sizes Current();
		bool operator==(const Sizes&) const = default;
	};

	/** @brief Queues the frame's evaluate. False when it has none. a_preset is Upscaling::Settings::presetDLSS. Render thread. */
	[[nodiscard]] bool EvaluateDLSS(uint32_t a_qualityMode, uint32_t a_preset);
	[[nodiscard]] bool EvaluateXeSS(uint32_t a_qualityMode);
	[[nodiscard]] bool EvaluateFSR(uint32_t a_qualityMode, float a_sharpness);

	/** @brief Render thread. The frame drew the world without its upscaler, so the next evaluate starts the upscaler's history again. */
	static void NoteWorldWithoutUpscaler();

	/**
	 * @brief Render thread, each world render. Frees DLSS's memory once the adopted revision does not run it and the GPU has finished its last
	 * evaluate. The FSR and XeSS plugins have no call to free theirs. Frame generation keeps its own.
	 */
	static void FreeUnusedDLSS(bool a_running);

	/** @brief Queues the frame's inputs for the frame generation that is loaded. Render thread. */
	void QueueFrameGenInputs();
	/**
	 * @brief Before a present into a frame generation swap chain: whether the frame's inputs were queued. DLSS-G needs tags at every
	 * present, so it gets null ones otherwise. Render thread.
	 */
	bool CheckFrameGenInputs();
	/** @brief Notes why the current render frame has no inputs. a_reason must be a string literal. Render thread. */
	static void NoteFrameGenSkip(const char* a_reason);
	/** @brief The reason, or null when the frame has its inputs. Render thread. */
	[[nodiscard]] static const char* FrameGenSkip();

	/**
	 * @brief Gives FSR frame generation the pacing for a frame rate that the limiter holds, or for one it does not. Render thread, each
	 * frame that presents into its swap chain.
	 */
	void UpdateFSRFrameGenPacing(bool a_limiterHoldsRate);

	void CaptureFSRFrameGenState();

	/** @brief Updates Reflex and its optional frame-limit interval in microseconds. a_useMarkers: it paces from the PCL markers. */
	void UpdateReflex(bool a_enable, bool a_boost, bool a_useMarkers, uint32_t a_frameLimitUs = 0);

	enum class PclMarker : uint32_t
	{
		SimulationStart = 0,
		SimulationEnd = 1,
		RenderSubmitStart = 2,
		RenderSubmitEnd = 3,
		PresentStart = 4,
		PresentEnd = 5,
		TriggerFlash = 7,
	};

	void SetPCLMarker(PclMarker a_marker);
	/** @brief The render frame id the markers use now, which native's present queues with the present. */
	uint32_t MarkerFrameId() const;
	/** @brief What frame generation has of the frame that is presented next, for the present history. Render thread. */
	Diagnostics::History::Presents::FrameGenInputs PresentedInputs() const;
	/** @brief a_marker for the render frame a_frameId. Any thread: the submission thread sets the present's two around the swap chain's Present. */
	void SetPCLMarkerForFrame(PclMarker a_marker, uint32_t a_frameId);

	/** @brief Native's render thread, before a routed render's adoption: Reflex's sleep, in place of the one in the input poll. */
	void ReflexSleepRender(bool a_sleeps);
	/** @brief Whether ReflexSleepRender sleeps now (Reflex on and pacing renders). Render thread. */
	bool ReflexSleepsRender() const;
	/** @brief Whether native's render thread marks each render frame's simulation for Reflex (ReflexSleepRender). */
	static bool RenderThreadSimulationMarkers();

	/** @brief DLSS-G's options that change. */
	struct DLSSGMode
	{
		bool on = false;
		Sizes sizes;
		uint32_t numFrames = 1;  // generated for each rendered frame
		bool autoMode = false;
		bool dynamic = false;
		float dynamicTargetFps = 0.0f;
		bool operator==(const DLSSGMode&) const = default;
	};
	/**
	 * @brief Queues DLSS-G's options for this frame's present. Its numFrames is limited to what the GPU can do. False when DLSS-G is not
	 * loaded. Render thread.
	 */
	bool SetDLSSGMode(DLSSGMode a_mode);
	/** @brief Render thread, each frame that presents into DLSS-G's swap chain: its first options for that swap chain, the mode off. */
	void EnsureDLSSGOptions();

	/** @brief Establishes the Streamline frame ID at render-frame start. */
	void BeginRenderFrame();

	/** @brief Queues a query of what DLSS-G can do on this GPU, until it has answered. Render thread. */
	void QueryDLSSGCapabilities();

	/** @brief Queues a read of DLSS-G's state behind the frame's present. Render thread. */
	void CaptureDLSSGPresentState();
	[[nodiscard]] uint32_t GetDLSSGMaxFramesToGenerate() const;

	/** @brief Returns the latest number of frames presented per rendered frame. */
	[[nodiscard]] uint32_t GetFrameGenerationMultiplier() const;
	/** @brief Running total of frames the FSR-FG swapchain has presented; difference for the true rate. */
	[[nodiscard]] uint64_t GetTotalPresentedFrames() const;
	/** @brief True when DLSS-G reports vertical sync is usable while it is generating (SL-VSYNC-011). */
	[[nodiscard]] bool IsDLSSGVsyncSupported() const;
	[[nodiscard]] bool IsDLSSGDynamicSupported() const;

	/**
	 * @brief Turns DLSS-G's mode off before the swap chain is replaced (a_replaced) or resized, as Streamline asks. PrepareFrameGeneration
	 * turns it on again. Render thread.
	 */
	void TurnDLSSGOffBeforeSwapchainChange(bool a_replaced);
	/**
	 * @brief Runs between a swap chain's destruction and the next one's creation, when alone Streamline allows a frame generation plugin's
	 * load change: loads the plugin of a_method, for which the next swap chain is made, and unloads the other. a_hdr: that swap chain is
	 * HDR10. False when a plugin refuses. Submission thread.
	 */
	bool CompleteSwapchainTeardown(FrameGen::Method a_method, bool a_hdr);

private:
	Streamline() = default;

	bool Initialize();

	bool triedInit = false;
	bool initialized = false;
	std::vector<uint32_t> loadedFeatures;
	std::wstring pluginDirectory;
	bool deviceSet = false;
	bool unavailable = false;  // Streamline could not be brought up

	bool featureDLSS = false;
	bool featureReflex = false;
	bool featureDLSSG = false;
	bool featureXeSS = false;
	bool featureFSR = false;
	bool featureFSRFG = false;

	bool fsrfgLacksQueues = false;
	uint64_t nativeAdapterLuid = 0;

	static constexpr uint32_t kVendorNvidia = 0x10DE;
	/** @brief Before slInit: the vendor decides what is loaded. */
	void ReadAdapterVendor();
	uint32_t gpuVendor = 0;  // 0: unknown
	std::string gpuName;
	bool isNvidiaGPU = false;
	bool isIntelGPU = false;
	bool isRTXBelow40Series = false;
};
