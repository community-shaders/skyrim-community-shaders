#include "Streamline.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/Upscaling.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "DXVKInterop.h"
#include "DxvkPresenter.h"
#include "FidelityFXD3D11.h"

#include "../../DxvkLoader.h"
#include "Utils/Switches.h"
#include "../../Globals.h"
#include "../../RenderGraph/Backend.h"
#include "../../RenderGraph/Native/Native.h"
#include "../../RenderGraph/Native/RenderThread.h"
#include "../../RenderGraph/FrameClock.h"
#include "../../RenderGraph/Backend.h"
#include "../../RenderGraph/RenderGraphRuntime.h"
#include "ORGUpscaling.h"
#include "Utils/Switches.h"
#include "../../State.h"
#include "../../Utils/Game.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <DirectXPackedVector.h>
#include <fstream>
#include <functional>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include "StreamlineInternal.h"

using namespace StreamlineDetail;

// FidelityFX's Vulkan backend assumes 3 frames in flight for its image views, and sl.fsr keeps them for this many.
static_assert(RenderGraph::FrameClock::kSlots <= sl::kFSRHostFramesInFlight, "raise kFSRHostFramesInFlight in sl_fsr.h");

namespace
{
	// Suppress only diagnostics that are both expected in this integration and repeated often
	// enough to drown the log. Anything reporting a feature degrading or failing outright stays
	// visible: those are exactly the lines that explain a silently non-working feature.
	//
	// Deliberately NOT suppressed, having each cost real debugging time:
	//   "is NOT supported, plugin will not function properly" — a hook Streamline could not
	//       install. Three of these fire on the DLSS-G path (CmdBindPipeline,
	//       CmdBindDescriptorSets, BeginCommandBuffer).
	//   "Invalid backbuffer resource extent"                  — a resource tagged with a 0x0
	//       extent, which sl.dlss_g sanitises and carries on from.
	bool IsBenignSLWarning(const char* a_msg)
	{
		if (!a_msg)
			return false;
		static constexpr const char* kBenign[] = {
			"setAsyncFrameMarker is not implemented",
			"RSync will not run because it was not initialized",
			"some DX/VK APIs were invoked before slInit",
			"reseting frame timer",
		};
		for (const char* needle : kBenign) {
			if (std::strstr(a_msg, needle))
				return true;
		}
		return false;
	}

	// Streamline repeats most warnings every frame. Emit each distinct message once so a real
	// diagnostic is visible without the log turning into a per-frame stream.
	bool ShouldLogSLWarningOnce(const char* a_msg)
	{
		static std::mutex s_mutex;
		static std::unordered_set<size_t> s_seen;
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
			logger::warn("[Streamline/SL] {}", a_msg);
			break;
		case sl::LogType::eWarn:
			// Previously logged at debug, which the default sink drops — so every surviving
			// Streamline warning was invisible anyway, and un-suppressing one changed nothing.
			if (ShouldLogSLWarningOnce(a_msg))
				logger::warn("[Streamline/SL] {}", a_msg);
			break;
		default:
			logger::trace("[Streamline/SL] {}", a_msg);
			break;
		}
	}

	std::filesystem::path GetStreamlineDir()
	{
		return DxvkLoader::GetRuntimeDir();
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

// RenderDoc's Vulkan layer does not expose VK_NVX_binary_import or VK_NVX_image_view_handle, and the
// interposer's vkCreateDevice fails with VK_ERROR_EXTENSION_NOT_PRESENT without them, which takes DXVK's
// device (normal and safe mode alike) and the game down with it. DLSS cannot run under RenderDoc anyway,
// so Streamline stands down and DXVK talks to the real loader.
static bool RenderDocLoaded()
{
	return GetModuleHandleW(L"renderdoc.dll") != nullptr;
}

void Streamline::PreloadInterposer()
{
	// Preload before DXVK creates VkInstance so its Vulkan loader aliases the interposer.
	if (g_sl.interposer)
		return;
	if (RenderDocLoaded()) {
		logger::info("[Streamline] renderdoc.dll is loaded: interposer not preloaded, DXVK uses the real Vulkan loader");
		return;
	}
	const auto slDir = GetStreamlineDir();
	if (slDir.empty())
		return;
	const auto interposerPath = (slDir / L"sl.interposer.dll").wstring();
	g_sl.interposer = LoadLibraryExW(interposerPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	logger::info("[Streamline] interposer preload for DXVK Vulkan interposition: {}",
		g_sl.interposer ? "mapped" : "FAILED (DXVK uses real driver)");
	if (!g_sl.interposer)
		return;
	// slInit must precede DXVK's VkInstance creation.
	Initialize();
}

// XeSS's Vulkan library builds its descriptor set layouts with VK_DESCRIPTOR_TYPE_MUTABLE_EXT, and Streamline reports it supported
// on devices without mutable descriptors (Pascal), where those layouts are invalid. False when the device lacks them.
static bool VulkanMutableDescriptorsSupported(PFN_vkGetInstanceProcAddr a_gipa, VkInstance a_instance, VkPhysicalDevice a_physicalDevice)
{
	if (!a_gipa || !a_instance || !a_physicalDevice)
		return false;
	const auto enumExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(a_gipa(a_instance, "vkEnumerateDeviceExtensionProperties"));
	const auto getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(a_gipa(a_instance, "vkGetPhysicalDeviceFeatures2"));
	if (!enumExts || !getFeatures2)
		return false;
	uint32_t count = 0;
	if (enumExts(a_physicalDevice, nullptr, &count, nullptr) != VK_SUCCESS)
		return false;
	std::vector<VkExtensionProperties> extensions(count);
	if (enumExts(a_physicalDevice, nullptr, &count, extensions.data()) != VK_SUCCESS)
		return false;
	// A structure of an extension the device lacks must not be chained into the query.
	const bool listed = std::any_of(extensions.begin(), extensions.begin() + count, [](const VkExtensionProperties& a_ext) {
		return std::strcmp(a_ext.extensionName, VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME) == 0;
	});
	if (!listed)
		return false;
	VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mutableFeatures{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT };
	VkPhysicalDeviceFeatures2 features{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	features.pNext = &mutableFeatures;
	getFeatures2(a_physicalDevice, &features);
	return mutableFeatures.mutableDescriptorType == VK_TRUE;
}

// What the frame generation plugins need of the GPU.
struct FrameGenHardware
{
	bool opticalFlow = false;     // DLSS-G: VK_NV_optical_flow
	uint32_t graphicsQueues = 0;  // the graphics family's queues, on the GPU with the most; 0 when Vulkan did not say
};

// Probe with the system loader before slInit decides which FG plugins to load. A nonzero a_luid (native mode) checks only the
// adapter the device is made on, so a second GPU's optical flow does not load DLSS-G for a device that lacks it.
static FrameGenHardware ProbeFrameGenHardware(uint64_t a_luid)
{
	FrameGenHardware hardware;
	wchar_t sysDir[MAX_PATH]{};
	if (!GetSystemDirectoryW(sysDir, MAX_PATH))
		return hardware;
	const auto vkPath = std::wstring(sysDir) + L"\\vulkan-1.dll";
	HMODULE vk = LoadLibraryExW(vkPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!vk) {
		logger::warn("[Streamline] system vulkan-1.dll unavailable - assuming no DLSS-G hardware");
		return hardware;
	}

	bool& found = hardware.opticalFlow;
	// Why the probe found nothing, when it isn't "the adapter has no optical flow": a Vulkan setup that can't see the adapter
	// at all also fails CS's device creation, and the log should say so rather than blame the GPU.
	std::string failure;
	uint32_t listed = 0;
	bool adapterListed = false;
	auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vk, "vkGetInstanceProcAddr"));
	auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(GetProcAddress(vk, "vkCreateInstance"));
	if (!gipa || !createInstance)
		failure = "the system vulkan-1.dll has no vkCreateInstance";
	if (gipa && createInstance) {
		VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
		app.apiVersion = VK_API_VERSION_1_1;
		VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
		ici.pApplicationInfo = &app;
		VkInstance instance = VK_NULL_HANDLE;
		const VkResult created = createInstance(&ici, nullptr, &instance);
		if (created != VK_SUCCESS || !instance)
			failure = std::format("vkCreateInstance failed with VkResult {}", static_cast<int>(created));
		if (created == VK_SUCCESS && instance) {
			auto enumDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
			auto enumExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gipa(instance, "vkEnumerateDeviceExtensionProperties"));
			auto destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
			auto getProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(instance, "vkGetPhysicalDeviceProperties2"));
			auto getQueues = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
			if (enumDevices && enumExts && (!a_luid || getProps2)) {
				uint32_t count = 0;
				enumDevices(instance, &count, nullptr);
				std::vector<VkPhysicalDevice> devices(count);
				enumDevices(instance, &count, devices.data());
				devices.resize(count);
				listed = count;
				for (auto dev : devices) {
					if (a_luid) {
						VkPhysicalDeviceIDProperties ids{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
						VkPhysicalDeviceProperties2 props{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ids };
						getProps2(dev, &props);
						uint64_t luid = 0;
						std::memcpy(&luid, ids.deviceLUID, sizeof(luid));
						if (!ids.deviceLUIDValid || luid != a_luid)
							continue;
					}
					adapterListed = true;
					if (getQueues) {
						uint32_t familyCount = 0;
						getQueues(dev, &familyCount, nullptr);
						std::vector<VkQueueFamilyProperties> families(familyCount);
						getQueues(dev, &familyCount, families.data());
						// The first graphics family is the one the device takes its queues from.
						const auto graphics = std::ranges::find_if(families, [](const auto& a_family) { return (a_family.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0; });
						if (graphics != families.end())
							hardware.graphicsQueues = std::max(hardware.graphicsQueues, graphics->queueCount);
					}
					uint32_t extCount = 0;
					enumExts(dev, nullptr, &extCount, nullptr);
					std::vector<VkExtensionProperties> exts(extCount);
					enumExts(dev, nullptr, &extCount, exts.data());
					for (const auto& e : exts) {
						if (std::strcmp(e.extensionName, "VK_NV_optical_flow") == 0) {
							found = true;
							break;
						}
					}
				}
			}
			if (destroyInstance)
				destroyInstance(instance, nullptr);
		}
	}
	FreeLibrary(vk);
	if (failure.empty() && !adapterListed)
		failure = a_luid ? std::format("the Vulkan loader lists {} device(s), none with the adapter's LUID {:#018x} (its driver isn't "
										   "registered for Vulkan, or an implicit layer hides it)",
							   listed, a_luid) :
		                   "the Vulkan loader lists no devices";
	if (!failure.empty()) {
		logger::warn("[Streamline] hardware probe: Vulkan can't see {}: {}; DLSS-G is treated as unavailable",
			a_luid ? "the native device's adapter" : "any GPU", failure);
		return hardware;
	}
	logger::info("[Streamline] hardware probe: DLSS-G-class GPU (VK_NV_optical_flow) {}{}", found ? "present" : "absent",
		a_luid ? " on the native device's adapter" : "");
	if (Switches::On("CS_FORCE_FSR_FG")) {
		logger::info("[Streamline] CS_FORCE_FSR_FG=1: hardware probe reports no DLSS-G (FSR-FG path forced)");
		found = false;
	}
	// The device is made with the same cap (NativeDevice.cpp).
	if (const auto cap = Switches::Number("CS_ORG_VK_QUEUES"); a_luid && cap > 0)
		hardware.graphicsQueues = std::min(hardware.graphicsQueues, static_cast<uint32_t>(cap));
	return hardware;
}

bool Streamline::Initialize()
{
	if (triedInit)
		return initialized;
	triedInit = true;

	// Native D3D12: Streamline on the native D3D12 device (asked before the device exists, so the requested backend). CS's sl.fsr and
	// sl.xess run there too; sl.fsr_g is Vulkan-only and stands down. DLSS and Reflex run.
	const bool d3d12 = native && RenderGraph::Backend::Requested() == rhi::Backend::D3D12;

	if (RenderDocLoaded()) {
		logger::info("[Streamline] renderdoc.dll is loaded: Streamline features disabled for this session");
		MarkUnavailable();
		return false;
	}

	const auto slDir = GetStreamlineDir();
	if (slDir.empty()) {
		logger::warn("[Streamline] could not resolve plugin directory");
		MarkUnavailable();
		return false;
	}

	const auto interposerPath = (slDir / L"sl.interposer.dll").wstring();
	if (!g_sl.interposer)
		g_sl.interposer = LoadLibraryExW(interposerPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!g_sl.interposer) {
		logger::info("[Streamline] sl.interposer.dll not present in '{}' — Streamline features disabled", slDir.string());
		MarkUnavailable();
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
	if (!resolved) {
		FreeLibrary(g_sl.interposer);
		g_sl.interposer = nullptr;
		MarkUnavailable();
		return false;
	}

	const auto slDirWide = slDir.wstring();
	const wchar_t* pluginPaths[] = { slDirWide.c_str() };
	// The controller keeps at most one frame-generation feature loaded at runtime.
	const auto hardware = ProbeFrameGenHardware(native ? nativeAdapterLuid : 0);
	dlssgHardware = hardware.opticalFlow;
	// sl.fsr_g presents on graphics queues of its own: 3, beside the device's one (mirrors its slOnPluginLoad). A device that cannot
	// give a loaded plugin its queues gets no Streamline at all, which would take FSR and XeSS upscaling with it.
	constexpr uint32_t kFsrFrameGenQueues = 3;
	fsrfgLacksQueues = !d3d11 && !d3d12 && hardware.graphicsQueues && hardware.graphicsQueues < 1 + kFsrFrameGenQueues;

	// Frame generation needs Reflex and PCL. DLSS-G does not load without Reflex. FSR-FG needs PCL's present marker: without it
	// sl.common never recycles the input copies it makes each frame, and holds 32 frames of them (3.3 GB at 4K, past the budget of
	// a 16 GB card). They do make the interposer enable VK_NV_low_latency on DXVK's device, which Nsight Graphics refuses to capture,
	// so CS_STREAMLINE_REFLEX=0 leaves them out for a capture.
	const bool reflexRequested = ::Switches::Value("CS_STREAMLINE_REFLEX") != "0";
	// CS_STREAMLINE_DLSS=0 leaves DLSS and DLSS-G out. The probe above passes when any GPU has optical flow, and DXVK may run on
	// another one; the interposer then unloads the plugins whose extensions DXVK's device lacks.
	const bool dlssRequested = ::Switches::Value("CS_STREAMLINE_DLSS") != "0";
	// Native mode loads both frame generation plugins as guest does. Native unloads DLSS-G again before its first swap chain
	// (UnloadDLSSGBeforeFirstSwapchain), but slInit must load it so the device takes its extensions and queues.
	// System D3D11 loads DLSS alone: sl.fsr, sl.xess and the frame generation plugins have no D3D11 backend, and Reflex is not
	// offered there.
	std::vector<sl::Feature> featuresToLoad;
	if (!d3d11)
		featuresToLoad = { sl::kFeatureFSR, sl::kFeatureXeSS };
	if (!d3d11 && !fsrfgLacksQueues)
		featuresToLoad.push_back(sl::kFeatureFSR_G);
	if (fsrfgLacksQueues)
		logger::info("[Streamline] FSR-FG is not loaded: it needs {} graphics queues, and the graphics driver offers {}", 1 + kFsrFrameGenQueues, hardware.graphicsQueues);
	if (dlssRequested)
		featuresToLoad.push_back(sl::kFeatureDLSS);
	else
		logger::info("[Streamline] CS_STREAMLINE_DLSS=0: DLSS and DLSS-G are not loaded");
	if (featuresToLoad.empty()) {
		MarkUnavailable();
		return false;
	}
	if (reflexRequested && !d3d11) {
		featuresToLoad.push_back(sl::kFeatureReflex);
		featuresToLoad.push_back(sl::kFeaturePCL);
	}
	if (dlssgHardware && reflexRequested && dlssRequested && !d3d11)
		featuresToLoad.push_back(sl::kFeatureDLSS_G);
	else if (native)
		logger::info("[Streamline] DLSS-G is not loaded for the native device: {}", !dlssgHardware ? "its adapter has no optical flow hardware" :
																					 !dlssRequested ? "CS_STREAMLINE_DLSS=0" :
																									  "CS_STREAMLINE_REFLEX=0");
	if (reflexRequested && !d3d11)
		logger::info("[Streamline] Reflex and PCL loaded{} (CS_STREAMLINE_REFLEX=0 leaves them out)",
			std::ranges::find(featuresToLoad, sl::kFeatureDLSS_G) != featuresToLoad.end() ? ", and DLSS-G" : "");
	else if (!d3d11)
		logger::warn("[Streamline] CS_STREAMLINE_REFLEX=0: no Reflex, PCL or DLSS-G; FSR-FG would hold 32 frames of input copies in VRAM");

	sl::Preferences pref{};
	pref.renderAPI = d3d11 ? sl::RenderAPI::eD3D11 : d3d12 ? sl::RenderAPI::eD3D12 : sl::RenderAPI::eVulkan;
	pref.flags |= sl::PreferenceFlags::eUseFrameBasedResourceTagging;
	// Native mode: BasicRHI creates the device and calls Streamline's swap chain and command hooks itself (manual hooking). System
	// D3D11 hands Streamline the game's device after it exists and needs none of its hooks, since only DLSS's evaluate runs.
	if (native || d3d11)
		pref.flags |= sl::PreferenceFlags::eUseManualHooking;
	loadedFeatures.assign(featuresToLoad.begin(), featuresToLoad.end());
	pluginDirectory = slDirWide;
	pref.featuresToLoad = featuresToLoad.data();
	pref.numFeaturesToLoad = static_cast<uint32_t>(featuresToLoad.size());
	pref.pathsToPlugins = pluginPaths;
	pref.numPathsToPlugins = 1;
	pref.engine = sl::EngineType::eCustom;
	pref.engineVersion = "1.0";
	pref.projectId = "a0f57b54-1daf-4934-90ae-c4035c19df04";
	if (Switches::On("CS_SL_VERBOSE"))
		pref.logLevel = sl::LogLevel::eVerbose;
	else
		pref.logLevel = sl::LogLevel::eDefault;
	pref.logMessageCallback = &LogCallback;

	const sl::Result res = g_sl.slInit(pref, sl::kSDKVersion);
	if (res != sl::Result::eOk) {
		logger::warn("[Streamline] slInit failed (result {}) — Streamline features disabled", static_cast<int>(res));
		FreeLibrary(g_sl.interposer);
		g_sl.interposer = nullptr;
		MarkUnavailable();
		return false;
	}

	initialized = true;
	logger::info("[Streamline] initialized on {}{} (SDK {}.{}.{})", d3d11 ? "D3D11" : d3d12 ? "D3D12" : "Vulkan", native ? " for the native device (manual hooking)" : "",
		SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
	return true;
}

bool Streamline::InitializeForNative(uint64_t a_adapterLuid)
{
	if (triedInit)
		return initialized && native;
	native = true;
	nativeAdapterLuid = a_adapterLuid;
	return Initialize();
}

void Streamline::UnloadDLSSGBeforeFirstSwapchain()
{
	if (!initialized || !native || std::ranges::find(loadedFeatures, static_cast<uint32_t>(sl::kFeatureDLSS_G)) == loadedFeatures.end())
		return;
	// Not supported on this adapter: Streamline refuses the change, and the plugin never attaches.
	const sl::Result result = g_sl.slSetFeatureLoaded ? g_sl.slSetFeatureLoaded(sl::kFeatureDLSS_G, false) : sl::Result::eErrorMissingOrInvalidAPI;
	g_dlssgDesiredLoaded.store(false, std::memory_order_release);
	g_dlssgCurrentlyLoaded.store(false, std::memory_order_release);
	logger::info("[Streamline] DLSS-G unloaded before the native device's first swap chain (result {}); it loads again at a presentation replacement",
		static_cast<int>(result));
}

void* Streamline::InterposerModule() const
{
	return initialized ? g_sl.interposer : nullptr;
}

void Streamline::SetNativeDevice(void* a_vkInstance, void* a_vkGetInstanceProcAddr, void* a_vkPhysicalDevice, uint64_t a_luid)
{
	if (!initialized || !native || vulkanDeviceSet)
		return;
	vulkanDeviceSet = true;
	sl::AdapterInfo adapter{};
	if (a_vkPhysicalDevice) {
		adapter.vkPhysicalDevice = a_vkPhysicalDevice;
	} else {
		adapter.deviceLUID = reinterpret_cast<uint8_t*>(&a_luid);
		adapter.deviceLUIDSizeInBytes = sizeof(a_luid);
	}
	const auto supported = [&](sl::Feature f) {
		if (std::ranges::find(loadedFeatures, static_cast<uint32_t>(f)) == loadedFeatures.end())
			return false;
		const sl::Result r = g_sl.slIsFeatureSupported(f, adapter);
		if (r != sl::Result::eOk)
			logger::info("[Streamline] feature {} unsupported on the native device (result {})", f, static_cast<int>(r));
		return r == sl::Result::eOk;
	};
	featureDLSS = supported(sl::kFeatureDLSS);
	featureReflex = supported(sl::kFeatureReflex);
	featureXeSS = supported(sl::kFeatureXeSS);
	if (featureXeSS && a_vkPhysicalDevice &&
		!VulkanMutableDescriptorsSupported(reinterpret_cast<PFN_vkGetInstanceProcAddr>(a_vkGetInstanceProcAddr), static_cast<VkInstance>(a_vkInstance),
			static_cast<VkPhysicalDevice>(a_vkPhysicalDevice))) {
		logger::info("[Streamline] XeSS off: the native Vulkan device has no mutable descriptors, which XeSS's Vulkan library needs");
		featureXeSS = false;
	}
	featureFSR = supported(sl::kFeatureFSR);
	featureDLSSG = dlssgHardware && supported(sl::kFeatureDLSS_G);
	featureFSRFG = supported(sl::kFeatureFSR_G);
	if (featureDLSS) {
		g_sl.slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", reinterpret_cast<void*&>(g_sl.slDLSSGetOptimalSettings));
		g_sl.slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", reinterpret_cast<void*&>(g_sl.slDLSSSetOptions));
		featureDLSS = g_sl.slDLSSSetOptions != nullptr;
	}
	if (featureReflex) {
		g_sl.slGetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", reinterpret_cast<void*&>(g_sl.slReflexSetOptions));
		g_sl.slGetFeatureFunction(sl::kFeatureReflex, "slReflexSleep", reinterpret_cast<void*&>(g_sl.slReflexSleep));
		g_sl.slGetFeatureFunction(sl::kFeatureReflex, "slReflexGetState", reinterpret_cast<void*&>(g_sl.slReflexGetState));
		featureReflex = g_sl.slReflexSetOptions != nullptr && g_sl.slReflexSleep != nullptr;
	}
	g_sl.slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", reinterpret_cast<void*&>(g_sl.slPCLSetMarker));
	if (featureFSR) {
		g_sl.slGetFeatureFunction(sl::kFeatureFSR, "slFSRSetOptions", reinterpret_cast<void*&>(g_sl.slFSRSetOptions));
		featureFSR = g_sl.slFSRSetOptions != nullptr;
	}
	if (featureXeSS) {
		g_sl.slGetFeatureFunction(sl::kFeatureXeSS, "slXeSSSetOptions", reinterpret_cast<void*&>(g_sl.slXeSSSetOptions));
		featureXeSS = g_sl.slXeSSSetOptions != nullptr;
	}
	if (featureFSRFG) {
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationSetOptions", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationSetOptions));
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRGetFrameGenState", reinterpret_cast<void*&>(g_sl.slFSRGetFrameGenState));
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationDiscardPreparedFrame", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationDiscardPreparedFrame));
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationOwnsSwapchain", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationOwnsSwapchain));
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationCompleteSwapchainTeardown", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationCompleteSwapchainTeardown));
		featureFSRFG = g_sl.slFSRFrameGenerationSetOptions != nullptr && g_sl.slFSRGetFrameGenState != nullptr &&
		               g_sl.slFSRFrameGenerationCompleteSwapchainTeardown != nullptr;
	}
	// The functions resolve while the plugin is unloaded (UnloadDLSSGBeforeFirstSwapchain). It stays unloaded until the controller
	// loads it at a presentation replacement.
	if (featureDLSSG) {
		g_sl.slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", reinterpret_cast<void*&>(g_sl.slDLSSGSetOptions));
		g_sl.slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", reinterpret_cast<void*&>(g_sl.slDLSSGGetState));
		featureDLSSG = g_sl.slDLSSGSetOptions != nullptr && g_sl.slDLSSGGetState != nullptr;
	}
	if (!featureDLSSG)
		logger::info("[Streamline] DLSS-G unsupported on the native device: {}", !dlssgHardware ? "no optical flow hardware on its adapter" :
																				  std::ranges::find(loadedFeatures, static_cast<uint32_t>(sl::kFeatureDLSS_G)) == loadedFeatures.end() ?
																									   "not loaded (CS_STREAMLINE_DLSS or CS_STREAMLINE_REFLEX)" :
																									   "Streamline refused it on this adapter, or its functions are missing");
	// Loaded from slInit, as in guest. The controller unloads it at a presentation replacement while frame generation is off.
	if (featureFSRFG) {
		g_fsrfgDesiredLoaded.store(true, std::memory_order_release);
		g_fsrfgCurrentlyLoaded.store(true, std::memory_order_release);
	}
	// The vendor from the adapter, as SetVulkanDevice reads it from Vulkan: DXGI names the adapter the native device was made on.
	winrt::com_ptr<IDXGIFactory4> factory;
	if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) {
		LUID luid{ static_cast<DWORD>(a_luid & 0xFFFFFFFFu), static_cast<LONG>(a_luid >> 32) };
		winrt::com_ptr<IDXGIAdapter1> dxgiAdapter;
		DXGI_ADAPTER_DESC1 desc{};
		if (a_luid && SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(dxgiAdapter.put()))) && SUCCEEDED(dxgiAdapter->GetDesc1(&desc))) {
			isNvidiaGPU = desc.VendorId == 0x10DE;
			isIntelGPU = desc.VendorId == 0x8086;
			constexpr uint32_t kFirstAdaDeviceID = 0x2600;
			isRTXBelow40Series = isNvidiaGPU && desc.DeviceId < kFirstAdaDeviceID;
		}
	}
	logger::info("[Streamline] native device feature support: DLSS={} Reflex={} FSR={} XeSS={} FSR-G={} DLSS-G={}; NVIDIA {}",
		featureDLSS, featureReflex, featureFSR, featureXeSS, featureFSRFG, featureDLSSG, isNvidiaGPU);
}

void Streamline::InitializeForD3D11(ID3D11Device* a_device)
{
	if (d3d11 || triedInit || !a_device)
		return;
	d3d11 = true;
	featureFSR = FidelityFXD3D11::Available();

	winrt::com_ptr<IDXGIDevice> dxgiDevice;
	winrt::com_ptr<IDXGIAdapter> dxgiAdapter;
	DXGI_ADAPTER_DESC desc{};
	if (SUCCEEDED(a_device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) && SUCCEEDED(dxgiDevice->GetAdapter(dxgiAdapter.put())) &&
		SUCCEEDED(dxgiAdapter->GetDesc(&desc))) {
		isNvidiaGPU = desc.VendorId == 0x10DE;
		isIntelGPU = desc.VendorId == 0x8086;
		constexpr uint32_t kFirstAdaDeviceID = 0x2600;
		isRTXBelow40Series = isNvidiaGPU && desc.DeviceId < kFirstAdaDeviceID;
	}

	if (Initialize()) {
		if (const sl::Result result = slSetD3DDevice(a_device); result != sl::Result::eOk)
			logger::warn("[Streamline] slSetD3DDevice failed (result {}); DLSS is off", static_cast<int>(result));
		else if (std::ranges::find(loadedFeatures, static_cast<uint32_t>(sl::kFeatureDLSS)) != loadedFeatures.end()) {
			sl::AdapterInfo adapter{};
			adapter.deviceLUID = reinterpret_cast<uint8_t*>(&desc.AdapterLuid);
			adapter.deviceLUIDSizeInBytes = sizeof(desc.AdapterLuid);
			const sl::Result supported = g_sl.slIsFeatureSupported(sl::kFeatureDLSS, adapter);
			if (supported == sl::Result::eOk) {
				g_sl.slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", reinterpret_cast<void*&>(g_sl.slDLSSGetOptimalSettings));
				g_sl.slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", reinterpret_cast<void*&>(g_sl.slDLSSSetOptions));
				featureDLSS = g_sl.slDLSSSetOptions != nullptr;
			} else
				logger::info("[Streamline] DLSS unsupported on the D3D11 device's adapter (result {})", static_cast<int>(supported));
		}
	}
	logger::info("[Streamline] system D3D11 upscalers: DLSS={} (Streamline's D3D11 backend) FSR={} (FidelityFX D3D11); NVIDIA {}", featureDLSS,
		featureFSR, isNvidiaGPU);
}

void Streamline::SetVulkanDevice()
{
	if (!initialized || vulkanDeviceSet)
		return;

	auto* dxvk = DXVKInterop::GetSingleton();
	if (!dxvk || !dxvk->IsAvailable()) {
		logger::warn("[Streamline] DXVK interop unavailable — cannot hand Vulkan device to SL");
		return;
	}

	vulkanDeviceSet = true;

	// Probe support against DXVK's physical device.
	sl::AdapterInfo adapter{};
	adapter.vkPhysicalDevice = dxvk->GetPhysicalDevice();
	const auto supported = [&](sl::Feature f) {
		const sl::Result r = g_sl.slIsFeatureSupported(f, adapter);
		if (r != sl::Result::eOk)
			logger::info("[Streamline] feature {} unsupported (result {})", f, static_cast<int>(r));
		return r == sl::Result::eOk;
	};

	featureDLSS = supported(sl::kFeatureDLSS);
	featureReflex = supported(sl::kFeatureReflex);
	featureDLSSG = supported(sl::kFeatureDLSS_G);
	featureXeSS = supported(sl::kFeatureXeSS);
	if (featureXeSS && !VulkanMutableDescriptorsSupported(dxvk->GetInstanceProcAddr(), dxvk->GetInstance(), dxvk->GetPhysicalDevice())) {
		logger::info("[Streamline] XeSS off: DXVK's Vulkan device has no mutable descriptors, which XeSS's Vulkan library needs");
		featureXeSS = false;
	}
	featureFSR = supported(sl::kFeatureFSR);
	featureFSRFG = supported(sl::kFeatureFSR_G);

	if (featureDLSS) {
		g_sl.slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", reinterpret_cast<void*&>(g_sl.slDLSSGetOptimalSettings));
		g_sl.slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", reinterpret_cast<void*&>(g_sl.slDLSSSetOptions));
		featureDLSS = g_sl.slDLSSSetOptions != nullptr;
	}
	if (featureReflex) {
		g_sl.slGetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", reinterpret_cast<void*&>(g_sl.slReflexSetOptions));
		g_sl.slGetFeatureFunction(sl::kFeatureReflex, "slReflexSleep", reinterpret_cast<void*&>(g_sl.slReflexSleep));
		g_sl.slGetFeatureFunction(sl::kFeatureReflex, "slReflexGetState", reinterpret_cast<void*&>(g_sl.slReflexGetState));
		featureReflex = g_sl.slReflexSetOptions != nullptr && g_sl.slReflexSleep != nullptr;
	}
	g_sl.slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", reinterpret_cast<void*&>(g_sl.slPCLSetMarker));
	logger::info("[Streamline] PCL latency markers {}", g_sl.slPCLSetMarker ? "available" : "unavailable");
	if (featureDLSSG) {
		g_sl.slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", reinterpret_cast<void*&>(g_sl.slDLSSGSetOptions));
		g_sl.slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", reinterpret_cast<void*&>(g_sl.slDLSSGGetState));
		featureDLSSG = g_sl.slDLSSGSetOptions != nullptr && g_sl.slDLSSGGetState != nullptr;
	}
	if (featureFSR) {
		g_sl.slGetFeatureFunction(sl::kFeatureFSR, "slFSRSetOptions", reinterpret_cast<void*&>(g_sl.slFSRSetOptions));
		featureFSR = g_sl.slFSRSetOptions != nullptr;
	}
	if (featureFSRFG) {
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationSetOptions", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationSetOptions));
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRGetFrameGenState", reinterpret_cast<void*&>(g_sl.slFSRGetFrameGenState));
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationDiscardPreparedFrame", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationDiscardPreparedFrame));
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationOwnsSwapchain", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationOwnsSwapchain));
		g_sl.slGetFeatureFunction(sl::kFeatureFSR_G, "slFSRFrameGenerationCompleteSwapchainTeardown", reinterpret_cast<void*&>(g_sl.slFSRFrameGenerationCompleteSwapchainTeardown));
		featureFSRFG = g_sl.slFSRFrameGenerationSetOptions != nullptr &&
			g_sl.slFSRFrameGenerationDiscardPreparedFrame != nullptr &&
			g_sl.slFSRFrameGenerationOwnsSwapchain != nullptr &&
			g_sl.slFSRFrameGenerationCompleteSwapchainTeardown != nullptr;
	}
	if (featureXeSS) {
		g_sl.slGetFeatureFunction(sl::kFeatureXeSS, "slXeSSSetOptions", reinterpret_cast<void*&>(g_sl.slXeSSSetOptions));
		featureXeSS = g_sl.slXeSSSetOptions != nullptr;
	}

	const bool frameGenerationInteropReady = FrameGen::DxvkPresenter::Get().HasFrameGenerationInterop();
	featureDLSSG = featureDLSSG && dlssgHardware && frameGenerationInteropReady;
	featureFSRFG = featureFSRFG && frameGenerationInteropReady &&
	               dxvk->FrameGenerationQueueInteropReady();

	if (featureDLSSG) {
		g_dlssgDesiredLoaded.store(true, std::memory_order_release);
		g_dlssgCurrentlyLoaded.store(true, std::memory_order_release);
	}
	if (featureFSRFG) {
		g_fsrfgDesiredLoaded.store(true, std::memory_order_release);
		g_fsrfgCurrentlyLoaded.store(true, std::memory_order_release);
	}

	logger::info("[Streamline] feature support: DLSS={} Reflex={} DLSS-G={} FSR={} FSR-G={} XeSS={} (FSR-FG fns {})",
		featureDLSS, featureReflex, featureDLSSG, featureFSR, featureFSRFG, featureXeSS,
		g_sl.slFSRFrameGenerationSetOptions && g_sl.slFSRFrameGenerationDiscardPreparedFrame &&
			g_sl.slFSRFrameGenerationOwnsSwapchain &&
			g_sl.slFSRFrameGenerationCompleteSwapchainTeardown ? "ok" : "missing");

	// Use Vulkan IDs because the D3D create hook may not see the adapter.
	if (auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
			dxvk->GetInstanceProcAddr()(dxvk->GetInstance(), "vkGetPhysicalDeviceProperties"))) {
		VkPhysicalDeviceProperties props{};
		getProps(dxvk->GetPhysicalDevice(), &props);
		isNvidiaGPU = props.vendorID == 0x10DE;
		// XeSS only runs its XMX path on Intel Arc. Everywhere else it falls back to DP4a, which
		// is a materially softer image at the same quality preset -- that is XeSS behaving as
		// designed, not the integration misbehaving, and it is worth saying so in the UI.
		isIntelGPU = props.vendorID == 0x8086;
		// Ada (RTX 40) and everything after it carry device IDs from 0x2600 up -- AD102 0x2684,
		// AD103 0x2704, AD107 0x2882, Blackwell GB202 0x2B85 -- while Ampere tops out in 0x25xx
		// and Turing sits in 0x1Exx-0x1Fxx. Test for Ada-or-newer directly. Allowlisting the
		// Ampere and Turing ranges instead meant every ID outside them fell through to "RTX 40+",
		// so Pascal, Maxwell and the tensor-less GTX 16xx were all reported as RTX 40+ and handed
		// preset M: a GTX 1080 Ti (0x1B06) logged as "RTX 40+ (M)".
		constexpr uint32_t kFirstAdaDeviceID = 0x2600;
		isRTXBelow40Series = isNvidiaGPU && props.deviceID < kFirstAdaDeviceID;
		logger::info("[Streamline] GPU vendor=0x{:04X} device=0x{:04X} -> DLSS preset group: {}",
			props.vendorID, props.deviceID,
			!isNvidiaGPU        ? "non-NVIDIA (default)" :
				isRTXBelow40Series ? "Ampere or older (J)" :
									 "Ada or newer (M)");
	}
}

namespace StreamlineDetail
{
sl::FrameToken* TokenForFrame(uint32_t a_frameId)
{
	sl::FrameToken* token = nullptr;
	if (g_sl.slGetNewFrameToken(token, &a_frameId) != sl::Result::eOk)
		return nullptr;
	return token;
}

sl::FrameToken* RenderFrameToken()
{
	return TokenForFrame(g_sl.renderFrameId.load(std::memory_order_acquire));
}
}  // namespace StreamlineDetail

void Streamline::BeginRenderFrame()
{
	// Native mode records the prepare and presents on the submission thread, so a discard from this thread would race with them.
	// A present there that finds nothing prepared passes the frame through.
	if (!native && g_fsrfgCurrentlyLoaded.load(std::memory_order_acquire))
		(void)DiscardFSRFrameGenerationPreparedFrame();
	// The render frame's identity, the id SimulationStart used for the snapshot it renders first. It must be strictly
	// increasing -- which the tag and constant keying and CS's own once-per-frame guards (s_evalFrameByVp / s_constFrameByVp)
	// require: a repeated index reads as "already evaluated" and silently dropped every second FSR-FG evaluation, measured
	// 11-12 evaluations per second against 20-21 rendered frames with output ~24% under target. A second call in one render
	// frame takes the next id. One id per frame also keeps sl.dlss_g from querying a frame Streamline has no record of at
	// present time:
	//   commonInterface.h:622[get] Unable to find 'common' constants for frame
	//   commonInterface.h:256[getTaggedResource] Failed to find global tag 'kBufferTypeDepth'
	// which interpolates without depth or motion vectors and shows up as an occasional generated
	// frame collapsing towards a corner.
	const uint32_t frame = static_cast<uint32_t>(Snapshot::Render().frame);
	const uint32_t previous = g_sl.renderFrameId.load(std::memory_order_acquire);
	uint32_t id = frame > previous ? frame : previous + 1u;
	// Native's render thread slept for this frame with the id it reserved (ReflexSleepRender).
	id = (std::max)(id, g_sl.sleptRenderFrameId.exchange(0, std::memory_order_acq_rel));
	// The first render of a game update's snapshot takes the update's simulation id when it is still ahead: Reflex then sees the
	// update's simulation and its render as one frame. A repeat has no simulation of its own.
	if (const auto& snapshot = Snapshot::Current(); snapshot && !Snapshot::Render().repeat)
		id = (std::max)(id, SimFrameIdOf(snapshot->id));
	g_sl.renderFrameId.store(id, std::memory_order_release);
	g_sl.dlssgTaggedThisFrame = false;
	g_sl.fsrfgPreparedThisFrame.store(false, std::memory_order_release);
	g_sl.fsrfgSkipReason.store("the frame ran no world post-processing (no scene rendered)", std::memory_order_release);
}

void Streamline::NoteFrameGenSkip(const char* a_reason)
{
	g_sl.fsrfgSkipReason.store(a_reason, std::memory_order_release);
}
