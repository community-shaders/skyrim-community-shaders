#include "Streamline.h"
#include "Features/Upscaling.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "../../Globals.h"
#include "../../RenderGraph/Fatal.h"
#include "../../RenderGraph/FrameClock.h"
#include "../../RenderGraph/Mode.h"
#include "../../RenderGraph/Native/Native.h"
#include "../../RenderGraph/Native/RenderThread.h"
#include "../../RenderGraph/RenderGraphRuntime.h"
#include "../../State.h"
#include "../../Utils/Game.h"
#include "UpscalingPasses.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Switches.h"

#include "StreamlineInternal.h"
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <unordered_set>

using namespace StreamlineDetail;

// FidelityFX's Vulkan backend assumes 3 frames in flight for its image views, and sl.fsr keeps them for this many.
static_assert(RenderGraph::FrameClock::kSlots <= sl::kFSRHostFramesInFlight, "raise kFSRHostFramesInFlight in sl_fsr.h");

namespace
{
	// Diagnostics that are both expected in this integration and repeated often enough to drown the log. Anything that reports a
	// feature degrading or failing stays visible.
	bool IsBenignSLWarning(const char* a_msg)
	{
		static constexpr const char* kBenign[] = {
			"setAsyncFrameMarker is not implemented",
			"RSync will not run because it was not initialized",
			"some DX/VK APIs were invoked before slInit",
			"reseting frame timer",
		};
		return a_msg && std::ranges::any_of(kBenign, [&](const char* a_needle) { return std::strstr(a_msg, a_needle) != nullptr; });
	}

	// Streamline repeats most warnings every frame, and the errors of a feature that keeps failing. Emit each distinct message once so a
	// real diagnostic is visible without the log turning into a per-frame stream.
	bool ShouldLogSLMessageOnce(std::string_view a_msg)
	{
		static std::mutex s_mutex;
		static std::unordered_set<size_t> s_seen;
		// The thread and the time in front ("[tid:45188][5s:008ms:167us]") differ in each repeat.
		if (const auto thread = a_msg.find("[tid:"); thread != std::string_view::npos) {
			if (const auto time = a_msg.find("][", thread); time != std::string_view::npos) {
				if (const auto end = a_msg.find(']', time + 1); end != std::string_view::npos)
					a_msg.remove_prefix(end + 1);
			}
		}
		const size_t key = std::hash<std::string_view>{}(a_msg);
		std::lock_guard<std::mutex> lock(s_mutex);
		return s_seen.insert(key).second;
	}

	void LogCallback(sl::LogType a_type, const char* a_msg)
	{
		static const bool s_verbose = Switches::On("CS_SL_VERBOSE");
		if (s_verbose) {
			logger::info("[Streamline/SL] {}", a_msg);
			return;
		}
		if (a_type == sl::LogType::eWarn && IsBenignSLWarning(a_msg))
			return;
		switch (a_type) {
		case sl::LogType::eError:
		case sl::LogType::eWarn:
			if (ShouldLogSLMessageOnce(a_msg))
				logger::warn("[Streamline/SL] {}", a_msg);
			break;
		default:
			// Which FSR version the device got explains a picture or a frame rate.
			if (a_msg && std::strstr(a_msg, "FidelityFX"))
				logger::info("[Streamline/SL] {}", a_msg);
			else
				logger::trace("[Streamline/SL] {}", a_msg);
			break;
		}
	}

	template <typename T>
	bool Resolve(T*& a_fn, const char* a_name)
	{
		a_fn = reinterpret_cast<T*>(GetProcAddress(g_sl.interposer, a_name));
		if (!a_fn)
			logger::warn("[Streamline] missing interposer export '{}'", a_name);
		return a_fn != nullptr;
	}
}

Streamline* Streamline::GetSingleton()
{
	static Streamline singleton;
	return &singleton;
}

// RenderDoc's Vulkan layer does not expose VK_NVX_binary_import or VK_NVX_image_view_handle, and without them the
// interposer's vkCreateDevice fails, which takes the game down. So Streamline stands down.
static bool RenderDocLoaded()
{
	return GetModuleHandleW(L"renderdoc.dll") != nullptr;
}

bool Streamline::Initialize()
{
	// The graphics mode, since the device does not exist yet.
	const bool d3d12 = RenderGraph::Mode::NativeD3D12();

	if (RenderDocLoaded()) {
		logger::info("[Streamline] renderdoc.dll is loaded: Streamline features disabled for this session");
		return false;
	}

	const auto slDir = Util::PathHelpers::GetRuntimeDir();
	if (slDir.empty()) {
		logger::warn("[Streamline] could not resolve plugin directory");
		return false;
	}

	const auto interposerPath = (slDir / L"sl.interposer.dll").wstring();
	g_sl.interposer = LoadLibraryExW(interposerPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!g_sl.interposer) {
		logger::info("[Streamline] sl.interposer.dll not present in '{}' — Streamline features disabled", slDir.string());
		return false;
	}

	const bool resolved =
		Resolve(g_sl.slInit, "slInit") &&
		Resolve(g_sl.slIsFeatureSupported, "slIsFeatureSupported") &&
		Resolve(g_sl.slGetNewFrameToken, "slGetNewFrameToken") &&
		Resolve(g_sl.slSetTagForFrame, "slSetTagForFrame") &&
		Resolve(g_sl.slSetConstants, "slSetConstants") &&
		Resolve(g_sl.slEvaluateFeature, "slEvaluateFeature") &&
		Resolve(g_sl.slGetFeatureFunction, "slGetFeatureFunction");

	Resolve(g_sl.slSetFeatureLoaded, "slSetFeatureLoaded");
	Resolve(g_sl.slFreeResources, "slFreeResources");
	if (!resolved) {
		FreeLibrary(g_sl.interposer);
		g_sl.interposer = nullptr;
		return false;
	}

	const auto slDirWide = slDir.wstring();
	const wchar_t* pluginPaths[] = { slDirWide.c_str() };
	// On another vendor's GPU nothing of NVIDIA's is asked for: their plugins start NVIDIA's libraries, which can reach for an NVIDIA
	// card beside the game's one.
	const bool otherVendor = IsOtherVendorGPU();

	// DLSS-G does not load without Reflex. FSR-FG needs PCL's present marker: without it sl.common never recycles the input copies it
	// makes each frame, several GB at 4K. They make the interposer enable VK_NV_low_latency, which Nsight Graphics refuses to
	// capture, so CS_STREAMLINE_REFLEX=0 leaves them out.
	const bool reflexRequested = ::Switches::Value("CS_STREAMLINE_REFLEX") != "0";
	// CS_STREAMLINE_DLSS=0 leaves DLSS and DLSS-G out.
	const bool dlssAllowed = ::Switches::Value("CS_STREAMLINE_DLSS") != "0";
	const bool dlssRequested = dlssAllowed && !otherVendor;
	// Both frame generation plugins are unloaded again before the first swap chain (UnloadFrameGenBeforeFirstSwapchain), but slInit must
	// load them so the device takes their extensions and queues. SetNativeDevice asks which of them it can run.
	std::vector<sl::Feature> featuresToLoad = { sl::kFeatureFSR, sl::kFeatureXeSS, sl::kFeatureFSR_G };
	if (dlssRequested)
		featuresToLoad.push_back(sl::kFeatureDLSS);
	else if (!dlssAllowed)
		logger::info("[Streamline] CS_STREAMLINE_DLSS=0: DLSS and DLSS-G are not loaded");
	if (otherVendor)
		logger::info("[Streamline] the game runs on '{}' (vendor {:#06x}), not an NVIDIA GPU: DLSS, DLSS-G and Reflex are not loaded", gpuName, gpuVendor);
	if (reflexRequested) {
		if (!otherVendor)
			featuresToLoad.push_back(sl::kFeatureReflex);
		featuresToLoad.push_back(sl::kFeaturePCL);
	}
	if (reflexRequested && dlssRequested)
		featuresToLoad.push_back(sl::kFeatureDLSS_G);
	else if (!otherVendor)
		logger::info("[Streamline] DLSS-G is not loaded for the native device: {}", !dlssRequested ? "CS_STREAMLINE_DLSS=0" : "CS_STREAMLINE_REFLEX=0");
	if (reflexRequested)
		logger::info("[Streamline] {}PCL loaded{} (CS_STREAMLINE_REFLEX=0 leaves them out)", otherVendor ? "" : "Reflex and ",
			std::ranges::contains(featuresToLoad, sl::kFeatureDLSS_G) ? ", and DLSS-G" : "");
	else
		logger::warn("[Streamline] CS_STREAMLINE_REFLEX=0: no Reflex, PCL or DLSS-G; FSR-FG would hold 32 frames of input copies in VRAM");

	sl::Preferences pref{};
	pref.renderAPI = d3d12 ? sl::RenderAPI::eD3D12 : sl::RenderAPI::eVulkan;
	pref.flags |= sl::PreferenceFlags::eUseFrameBasedResourceTagging;
	// BasicRHI creates the device and calls Streamline's swap chain and command hooks itself (manual hooking).
	pref.flags |= sl::PreferenceFlags::eUseManualHooking;
	loadedFeatures.assign(featuresToLoad.begin(), featuresToLoad.end());
	pluginDirectory = slDirWide;
	pref.featuresToLoad = featuresToLoad.data();
	pref.numFeaturesToLoad = static_cast<uint32_t>(featuresToLoad.size());
	pref.pathsToPlugins = pluginPaths;
	pref.numPathsToPlugins = 1;
	pref.engine = sl::EngineType::eCustom;
	pref.engineVersion = "1.0";
	pref.projectId = "f8776929-c969-43bd-ac2b-294b4de58aac";
	pref.logLevel = Switches::On("CS_SL_VERBOSE") ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
	pref.logMessageCallback = &LogCallback;

	const sl::Result res = g_sl.slInit(pref, sl::kSDKVersion);
	if (res != sl::Result::eOk) {
		logger::warn("[Streamline] slInit failed (result {}) — Streamline features disabled", static_cast<int>(res));
		FreeLibrary(g_sl.interposer);
		g_sl.interposer = nullptr;
		return false;
	}

	logger::info("[Streamline] initialized on {} for the native device (manual hooking) (SDK {}.{}.{})", d3d12 ? "D3D12" : "Vulkan",
		SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
	return true;
}

bool Streamline::InitializeForNative(uint64_t a_adapterLuid)
{
	if (triedInit)
		return initialized;
	triedInit = true;
	nativeAdapterLuid = a_adapterLuid;
	ReadAdapterVendor();
	initialized = Initialize();
	unavailable = !initialized;
	return initialized;
}

void Streamline::ReadAdapterVendor()
{
	winrt::com_ptr<IDXGIFactory4> factory;
	const LUID luid{ static_cast<DWORD>(nativeAdapterLuid & 0xFFFFFFFFu), static_cast<LONG>(nativeAdapterLuid >> 32) };
	winrt::com_ptr<IDXGIAdapter1> adapter;
	DXGI_ADAPTER_DESC1 desc{};
	if (!nativeAdapterLuid || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))) ||
		FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.put()))) || FAILED(adapter->GetDesc1(&desc))) {
		logger::warn("[Streamline] the native device's adapter could not be read: its vendor is unknown, and every feature is asked for");
		return;
	}
	gpuVendor = desc.VendorId;
	gpuName = Util::WStringToString(desc.Description);
	isNvidiaGPU = gpuVendor == kVendorNvidia;
	isIntelGPU = gpuVendor == 0x8086;
	// Ada (RTX 40) and newer have device IDs from 0x2600 up (AD102 0x2684, GB202 0x2B85); everything older is below, with Ampere
	// ending in 0x25xx.
	constexpr uint32_t kFirstAdaDeviceID = 0x2600;
	isRTXBelow40Series = isNvidiaGPU && desc.DeviceId < kFirstAdaDeviceID;
}

void Streamline::UnloadFrameGenBeforeFirstSwapchain()
{
	if (!initialized)
		return;
	for (const sl::Feature generator : { sl::kFeatureDLSS_G, sl::kFeatureFSR_G }) {
		if (!std::ranges::contains(loadedFeatures, generator))
			continue;
		// Not supported on this adapter: Streamline refuses the change, and the plugin never attaches.
		const sl::Result result = g_sl.slSetFeatureLoaded ? g_sl.slSetFeatureLoaded(generator, false) : sl::Result::eErrorMissingOrInvalidAPI;
		logger::info("[Streamline] {} unloaded before the native device's first swap chain (result {}); it loads again for a swap chain of its own",
			generator == sl::kFeatureDLSS_G ? "DLSS-G" : "FSR-FG", static_cast<int>(result));
	}
}

void* Streamline::InterposerModule() const
{
	return initialized ? g_sl.interposer : nullptr;
}

void Streamline::SetNativeDevice(void* a_vkPhysicalDevice, bool a_mutableDescriptors, uint64_t a_luid)
{
	if (!initialized || deviceSet)
		return;
	deviceSet = true;
	sl::AdapterInfo adapter{};
	if (a_vkPhysicalDevice) {
		adapter.vkPhysicalDevice = a_vkPhysicalDevice;
	} else {
		adapter.deviceLUID = reinterpret_cast<uint8_t*>(&a_luid);
		adapter.deviceLUIDSizeInBytes = sizeof(a_luid);
	}
	const auto supported = [&](sl::Feature f) {
		if (!std::ranges::contains(loadedFeatures, f))
			return false;
		// Streamline does not look at queues, and answers yes.
		if (RenderGraph::Engine::Native::StreamlineLacksQueues(f)) {
			logger::info("[Streamline] feature {} is off: the graphics driver offers too few graphics queues for it", f);
			return false;
		}
		const sl::Result r = g_sl.slIsFeatureSupported(f, adapter);
		if (r != sl::Result::eOk)
			logger::info("[Streamline] feature {} unsupported on the native device (result {})", f, static_cast<int>(r));
		return r == sl::Result::eOk;
	};
	featureDLSS = supported(sl::kFeatureDLSS) && cs_FindFunction(sl::kFeatureDLSS, "slDLSSSetOptions", g_sl.slDLSSSetOptions);
	featureReflex = supported(sl::kFeatureReflex) && cs_FindFunction(sl::kFeatureReflex, "slReflexSetOptions", g_sl.slReflexSetOptions) &&
	                cs_FindFunction(sl::kFeatureReflex, "slReflexSleep", g_sl.slReflexSleep);
	if (featureReflex)
		cs_FindFunction(sl::kFeatureReflex, "slReflexGetState", g_sl.slReflexGetState);
	cs_FindFunction(sl::kFeaturePCL, "slPCLSetMarker", g_sl.slPCLSetMarker);
	featureXeSS = supported(sl::kFeatureXeSS);
	// XeSS's Vulkan library builds its descriptor set layouts with VK_DESCRIPTOR_TYPE_MUTABLE_EXT, and Streamline reports it supported
	// on devices without mutable descriptors (Pascal), where those layouts are invalid.
	if (featureXeSS && a_vkPhysicalDevice && !a_mutableDescriptors) {
		logger::info("[Streamline] XeSS off: the native Vulkan device has no mutable descriptors, which XeSS's Vulkan library needs");
		featureXeSS = false;
	}
	featureXeSS = featureXeSS && cs_FindFunction(sl::kFeatureXeSS, "slXeSSSetOptions", g_sl.slXeSSSetOptions);
	featureFSR = supported(sl::kFeatureFSR) && cs_FindFunction(sl::kFeatureFSR, "slFSRSetOptions", g_sl.slFSRSetOptions);
	fsrfgLacksQueues = RenderGraph::Engine::Native::StreamlineLacksQueues(sl::kFeatureFSR_G);
	// The frame generation functions resolve while their plugins are unloaded (UnloadFrameGenBeforeFirstSwapchain). The plugins stay
	// unloaded until a swap chain is made for them (CompleteSwapchainTeardown).
	featureFSRFG = supported(sl::kFeatureFSR_G) && cs_FindFSRFrameGenFunctions();
	featureDLSSG = supported(sl::kFeatureDLSS_G) && cs_FindDLSSGFunctions();
	if (!featureDLSSG && !IsOtherVendorGPU())
		logger::info("[Streamline] DLSS-G unsupported on the native device: {}", !std::ranges::contains(loadedFeatures, sl::kFeatureDLSS_G) ?
																					 "not loaded (CS_STREAMLINE_DLSS or CS_STREAMLINE_REFLEX)" :
																					 "this adapter cannot run it, or its functions are missing");
	logger::info("[Streamline] native device feature support: DLSS={} Reflex={} FSR={} XeSS={} FSR-G={} DLSS-G={}; NVIDIA {}",
		featureDLSS, featureReflex, featureFSR, featureXeSS, featureFSRFG, featureDLSSG, isNvidiaGPU);
}

namespace StreamlineDetail
{
	const sl::FrameToken& TokenOf(uint32_t a_frameId)
	{
		sl::FrameToken* token = nullptr;
		if (g_sl.slGetNewFrameToken(token, &a_frameId) != sl::Result::eOk || !token)
			RenderGraph::Fatal("Streamline", "it gave no frame token");
		return *token;
	}
}  // namespace StreamlineDetail

Streamline::Sizes Streamline::Sizes::Current()
{
	const auto render = Util::RenderSize();
	const auto display = Util::DisplaySize();
	return { static_cast<uint32_t>(render.x), static_cast<uint32_t>(render.y), static_cast<uint32_t>(display.x), static_cast<uint32_t>(display.y) };
}

void Streamline::BeginRenderFrame()
{
	// Ids must be strictly increasing: a repeated one reads as "already evaluated", and FSR-FG's evaluation is silently dropped. So a
	// second call in one render frame takes the next id. Everything of a frame must use its one id, or sl.dlss_g finds no constants
	// at the present ("Unable to find 'common' constants for frame") and interpolates without depth or motion vectors.
	const uint32_t frame = static_cast<uint32_t>(Snapshot::Render().frame);
	const uint32_t previous = g_sl.renderFrameId.load(std::memory_order_acquire);
	uint32_t id = frame > previous ? frame : previous + 1u;
	// The render thread slept for this frame with the id it reserved (ReflexSleepRender).
	id = (std::max)(id, g_sl.sleptRenderFrameId.exchange(0, std::memory_order_acq_rel));
	// The first render of a game update's snapshot takes the update's simulation id when it is still ahead: Reflex then sees the
	// update's simulation and its render as one frame. A repeat has no simulation of its own.
	if (const auto& snapshot = Snapshot::Current(); snapshot && !Snapshot::Render().repeat)
		id = (std::max)(id, SimFrameIdOf(snapshot->id));
	g_sl.renderFrameId.store(id, std::memory_order_release);
	g_sl.inputsSkipped = "the frame ran no world post-processing (no scene rendered)";
}

const char* Streamline::FrameGenSkip()
{
	return g_sl.inputsSkipped;
}

void Streamline::NoteFrameGenSkip(const char* a_reason)
{
	g_sl.inputsSkipped = a_reason;
}
