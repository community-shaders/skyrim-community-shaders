#include "Hooks.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Features/Upscaling/ExternalLimits.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"

#include "CSEditor/EditorWindow.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "HangWatchdog.h"
#include "RenderGraph/GpuTimingSource.h"
#include "ShaderTools/LegacyGraphicsCompatibility.h"
#include "Simulation/Lane/Lane.h"
#include "Utils/Clocks.h"
#include "Utils/FormReload.h"
#include "Utils/GameThread.h"
#include "Utils/Modules.h"
#include "Utils/SystemInfo.h"
#include "Utils/VersionedRelocation.h"
#include <intrin.h>

#include "Aftermath.h"
#include "EngineFix.h"
#include "Feature.h"
#include "GameExit.h"
#include "Globals.h"
#include "Input/CursorGate.h"
#include "Input/PollRecord.h"
#include "Menu.h"
#include "Menu/HardwareCursor.h"
#include "RenderGraph/Native/FrameLimiter.h"
#include "RenderGraph/Native/FreeSlice.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "RenderGraph/Native/Presentation.h"
#include "RenderGraph/Native/RenderThread.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Util.h"

#include "CSEditor/SceneManager/WeatherTransition.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/Effects11.h"
#include "Features/ExtendedHorizon.h"
#include "Features/HDRDisplay.h"
#include "Features/InteriorSun.h"
#include "Features/PerformanceOverlay.h"
#include "Features/ProceduralAurora.h"
#include "Features/RemoteControl/FrameRecorder.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "Features/RenderDoc.h"
#include "Features/ScreenshotFeature.h"
#include "Features/SkySync.h"
#include "Features/Upscaling.h"
#include "Features/Upscaling/Streamline.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/Publication.h"
#include "Utils/FrameTiming.h"
#include "Utils/ImportCallSites.h"
#include "Vram/BlockTrim.h"

#include <unordered_map>
#include <vector>

namespace
{
	using ShaderBytecode = std::vector<std::uint8_t>;

	std::unordered_map<void*, std::shared_ptr<const ShaderBytecode>> ShaderBytecodeMap;
	std::mutex ShaderBytecodeMutex;
	[[maybe_unused]] const bool g_shaderBytecodeHolders = Snapshot::Holders::Register({ .name = "Hooks.ShaderBytecode", .bound = Snapshot::Holders::Bound::Process, .side = Snapshot::Holders::Side::Any, .count = [] {
																						   std::scoped_lock lock(ShaderBytecodeMutex);
																						   Snapshot::Holders::Count count{ .items = ShaderBytecodeMap.size() };
																						   for (const auto& [shader, bytecode] : ShaderBytecodeMap)
																							   count.bytes += bytecode ? bytecode->size() : 0;
																						   return count;
																					   },
		.limit = "unbounded, with shader dumping on only: one per engine shader ever created, keyed by its raw pointer",
		.holds = "a copy of an engine shader's bytecode" });
	std::mutex ShaderDumpMutex;

	void NormalizeLegacyUtilityDescriptors(const RE::BSShader& a_shader, uint& a_vertexDescriptor, uint& a_pixelDescriptor)
	{
		if (a_shader.shaderType.get() != RE::BSShader::Type::Utility ||
			!LegacyGraphicsCompatibility::IsLegacyVersion()) {
			return;
		}
		a_vertexDescriptor = LegacyGraphicsCompatibility::NormalizeLegacyUtilityDescriptor(a_vertexDescriptor);
		a_pixelDescriptor = LegacyGraphicsCompatibility::NormalizeLegacyUtilityDescriptor(a_pixelDescriptor);
	}
}

void RegisterShaderBytecode(void* Shader, const void* Bytecode, size_t BytecodeLength)
{
	if (!Shader || !Bytecode || BytecodeLength == 0) {
		logger::warn("Ignoring invalid shader bytecode capture (shader {}, bytecode {}, size {})", Shader, Bytecode, BytecodeLength);
		return;
	}

	// Grab a copy since the pointer isn't going to be valid forever
	auto codeCopy = std::make_shared<ShaderBytecode>(BytecodeLength);
	memcpy(codeCopy->data(), Bytecode, BytecodeLength);
	logger::debug("Saving shader at index {:x} with {} bytes:\t{:x}", (std::uintptr_t)Shader, BytecodeLength, (std::uintptr_t)Bytecode);
	std::scoped_lock lock(ShaderBytecodeMutex);
	ShaderBytecodeMap.insert_or_assign(Shader, std::move(codeCopy));
}

std::shared_ptr<const ShaderBytecode> GetShaderBytecode(void* Shader)
{
	logger::debug("Loading shader at index {:x}", (std::uintptr_t)Shader);
	std::scoped_lock lock(ShaderBytecodeMutex);
	const auto entry = ShaderBytecodeMap.find(Shader);
	return entry == ShaderBytecodeMap.end() ? nullptr : entry->second;
}

template <class ShaderType>
void DumpShader(const RE::BSShader* thisClass, const ShaderType* shader, std::span<const std::uint8_t> bytecode)
{
	static_assert(std::is_same_v<ShaderType, RE::BSGraphics::VertexShader> || std::is_same_v<ShaderType, RE::BSGraphics::PixelShader>);

	constexpr auto shaderExtStr = std::is_same_v<ShaderType, RE::BSGraphics::VertexShader> ? "vs" : "ps";
	constexpr auto shaderTypeStr = std::is_same_v<ShaderType, RE::BSGraphics::VertexShader> ? "vertex" : "pixel";
	const std::string_view loaderType = thisClass->fxpFilename ? thisClass->fxpFilename : "Unknown";
	const auto dumpPath = std::format("Data\\ShaderDump\\{}\\{:X}.{}.bin", loaderType, shader->id, shaderExtStr);
	const auto directoryPath = std::format("Data\\ShaderDump\\{}", loaderType);
	logger::debug("Dumping {} shader {} with id {:x} at {}", shaderTypeStr, loaderType, shader->id, dumpPath);

	std::scoped_lock lock(ShaderDumpMutex);
	if (!std::filesystem::is_directory(directoryPath)) {
		try {
			std::filesystem::create_directories(directoryPath);
		} catch (const std::filesystem::filesystem_error& ex) {
			logger::error("Failed to create folder: {}", ex.what());
			return;
		}
	}

	if (FILE* file; fopen_s(&file, dumpPath.c_str(), "wb") == 0) {
		fwrite(bytecode.data(), 1, bytecode.size(), file);
		fclose(file);
	}
}

struct BSShader_LoadShaders
{
	static void thunk(RE::BSShader* shader, std::uintptr_t stream)
	{
		func(shader, stream);

		auto state = globals::state;
		auto shaderCache = globals::shaderCache;
		DrawcallLimitFix::NoteShaderLoaded(*shader);
		for (const auto& entry : shader->vertexShaders) {
			auto vertexDescriptor = entry->id;
			auto pixelDescriptor = entry->id;
			NormalizeLegacyUtilityDescriptors(*shader, vertexDescriptor, pixelDescriptor);
			state->ModifyShaderLookup(*shader, vertexDescriptor, pixelDescriptor);
			DrawcallLimitFix::QueueStartupStages(*shader, false, vertexDescriptor);
			if (entry->shader && shaderCache->IsDump()) {
				if (const auto bytecode = GetShaderBytecode(RenderGraph::Engine::Tripwire::Unwrap(reinterpret_cast<IUnknown*>(entry->shader)))) {
					DumpShader(shader, entry, std::span(*bytecode));
				} else {
					logger::warn("No captured bytecode for vertex shader {} descriptor {:X}", shader->fxpFilename ? shader->fxpFilename : "Unknown", entry->id);
				}
			}
		}
		for (const auto& entry : shader->pixelShaders) {
			for (const bool deferred : { false, true }) {
				auto vertexDescriptor = entry->id;
				auto pixelDescriptor = entry->id;
				NormalizeLegacyUtilityDescriptors(*shader, vertexDescriptor, pixelDescriptor);
				state->ModifyShaderLookup(*shader, vertexDescriptor, pixelDescriptor, deferred);
				DrawcallLimitFix::QueueStartupStages(*shader, true, pixelDescriptor);
			}
			if (entry->shader && shaderCache->IsDump()) {
				if (const auto bytecode = GetShaderBytecode(RenderGraph::Engine::Tripwire::Unwrap(reinterpret_cast<IUnknown*>(entry->shader)))) {
					DumpShader(shader, entry, std::span(*bytecode));
				} else {
					logger::warn("No captured bytecode for pixel shader {} descriptor {:X}", shader->fxpFilename ? shader->fxpFilename : "Unknown", entry->id);
				}
			}
		}
		// The variants CS and its features add wait for their first use when nothing could keep them or the start does not wait for them.
		if (shaderCache->IsDiskCache() && !shaderCache->backgroundCompilation) {
			Feature::ForEachLoadedFeature("GenerateShaderPermutations", [shader](Feature* feature) {
				feature->GenerateShaderPermutations(shader);
			});
		}
	};
	static inline REL::Relocation<decltype(thunk)> func;
};

namespace GrassExtensions
{
	struct BSGrassShaderProperty_ctor
	{
		static RE::BSLightingShaderProperty* thunk(RE::BSLightingShaderProperty* property)
		{
			const uint64_t stackPointer = reinterpret_cast<uint64_t>(_AddressOfReturnAddress());
			const uint64_t lightingPropertyAddress = stackPointer + (REL::Module::IsAE() ? 0x68 : 0x70);
			auto* lightingProperty = *reinterpret_cast<RE::BSLightingShaderProperty**>(lightingPropertyAddress);

			RE::BSLightingShaderProperty* grassProperty = func(property);
			globals::features::truePBR.SetupGrassMaterial(lightingProperty, grassProperty);

			if (lightingProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting)) {
				grassProperty->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kEffectLighting, true);
			}

			return grassProperty;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace WeatherExtensions
{
	void DetachRetiredPrecipitation(const RE::NiPointer<RE::BSGeometry>& geometry, const RE::Precipitation* precipitation)
	{
		if (!geometry || (precipitation && (geometry == precipitation->currentPrecip || geometry == precipitation->lastPrecip)))
			return;
		if (auto* parent = geometry->parent) {
			parent->DetachChild(geometry.get());
			logger::warn("[Precipitation] Detached retired geometry {:X} from parent {:X}",
				reinterpret_cast<std::uintptr_t>(geometry.get()), reinterpret_cast<std::uintptr_t>(parent));
		}
	}

	struct Precipitation_Restore
	{
		static void thunk(RE::NiPointer<RE::BSGeometry>* geometry, RE::BGSShaderParticleGeometryData* data, float* cubeSize, float* density)
		{
			const auto previous = *geometry;
			func(geometry, data, cubeSize, density);
			if (previous != *geometry) {
				auto* sky = CS_ENGINE_READ(Sky, RE::Sky::GetSingleton());
				DetachRetiredPrecipitation(previous, sky ? sky->precip : nullptr);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Sky_UpdateColors
	{
		static void thunk(RE::Sky* sky, float a_delta)
		{
			func(sky, a_delta);
			// Moonlight colours feed Effects11's grading; the dim must follow it, as its colour filter lifts zero
			globals::features::skySync.ApplyMoonlightColors(sky);
			globals::features::skySync.AddFlashAmbient(sky);
			if (globals::features::effects11.loaded)
				globals::features::effects11.OnSkyUpdateColors(sky);
			globals::features::skySync.OnSkyUpdateColors(sky);
			globals::features::interiorSun.OnSkyUpdateColors();
			globals::features::proceduralAurora.OnSkyUpdate(sky);
			if (globals::features::extendedHorizon.loaded)
				globals::features::extendedHorizon.OnSkyUpdate();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Sky_UpdateWeather
	{
		static void thunk(RE::Sky* sky)
		{
			WeatherTransition::BeforeUpdate(sky);
			func(sky);
			WeatherTransition::AfterUpdate(sky);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Sky_SetDirectionalAmbientColors
	{
		static void thunk(Effects11::DirectionalAmbientColors& DirectionalAmbientColors, RE::NiColor* AmbientSpecularTint, float AmbientSpecularFresnel)
		{
			if (globals::features::effects11.loaded) {
				const SettingManager::ScopedFactors factors(globals::features::effects11.GameFactors());
				globals::features::effects11.CheckCommonData();
				if (globals::features::effects11.enableEffect) {
					// The engine passes Sky's own cube by reference, so overriding in place would
					// compound on every call Sky has not recomputed colors for.
					Effects11::DirectionalAmbientColors overridden = DirectionalAmbientColors;
					globals::features::effects11.OverrideAmbientLighting(overridden);
					if (auto* sky = CS_ENGINE_READ(Sky, globals::game::sky); sky && &DirectionalAmbientColors.directionalAmbientColors[0][0] == &sky->directionalAmbientColors[0][0])
						globals::features::effects11.BlendGradedAmbient(sky, overridden);
					func(overridden, AmbientSpecularTint, AmbientSpecularFresnel);
					return;
				}
			}

			func(DirectionalAmbientColors, AmbientSpecularTint, AmbientSpecularFresnel);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

struct IDXGISwapChain_Present
{
	static HRESULT WINAPI thunk(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
	{
		namespace PluginPresents = RenderGraph::Engine::Native::PluginPresents;
		// The game thread's call of other plugins' hooks: it ends no frame and shows none.
		if (PluginPresents::Running())
			return PluginPresents::Continue(This, SyncInterval, Flags);
		if (RenderGraph::Engine::Native::RenderThread::IsForeignPresent()) {
			RenderGraph::Engine::Native::RenderThread::ServeForeignPresent();
			return S_OK;
		}
		// A Present on the main thread is in Main::Update's render half, with the frame's jobs beside it: game writes post.
		const GameThread::BesideJobsScope besideJobs;
		RenderGraph::Engine::Native::FrameLimiter::NotePresentArguments(SyncInterval, Flags);
		PluginPresents::NoteEntry(SyncInterval, Flags, _ReturnAddress());
		const HRESULT retval = RenderFrameEnd(This, SyncInterval, Flags);
		PluginPresents::NoteResult(retval);
		RenderGraph::Engine::Native::RenderThread::NotePresented();
		return retval;
	}

	/** @brief The render side's frame end, on the thread that presents. It reads only the adopted snapshot, CS's frame and render-owned state. */
	static HRESULT RenderFrameEnd(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
	{
		// The frame-rate limit of a frame that native's render thread does not draw. Waiting here counts the work below toward the interval.
		if (const auto waited = ExternalLimits::WaitAtPresent(); waited.count() > 0)
			FrameTiming::AddWaitMs(std::chrono::duration<double, std::milli>(waited).count());
		RenderGraph::Engine::Native::RenderThread::NotePresentEntered();
		// Nsight Perf passes span one frame's rendering: ended before the overlay and Present, begun after.
		GpuCounters::OnPresentBegin();
		// A feature or the engine writing a target field is fatal.
		RenderGraph::Engine::Targets::CheckFields("at the present");

		ZoneScopedN("CS.Present");
#ifdef TRACY_ENABLE
		{
			// The render thread's CPU time since the last Present, for Tracy. Less than the period means the thread slept or waited.
			static std::int64_t lastCycles = 0;
			const auto cycles = Util::ThreadCycles();
			if (lastCycles)
				TracyPlot("CS.RenderThread.CpuMs", Util::CyclesToMs(cycles - lastCycles));
			lastCycles = cycles;
		}
#endif
		{
			ZoneScopedN("CS.Present.Begin");
			HangWatchdog::OnPresent();
		}

		{
			auto& up = globals::features::upscaling;
			up.PublishPacing();
			if (up.loaded) {
				SyncInterval = up.EffectiveVsync() ? 1u : 0u;
				if (up.FrameGenerationMethod() == FrameGen::Method::kDLSSG)
					Streamline::GetSingleton()->QueryDLSSGCapabilities();
			}
		}

		auto* streamline = Streamline::GetSingleton();
		streamline->SetPCLMarker(Streamline::PclMarker::RenderSubmitEnd);
		streamline->SetPCLMarker(Streamline::PclMarker::TriggerFlash);

		FrameAnchors::Run(FrameAnchors::Anchor::Present);

		HRESULT retval;
		{
			ZoneScopedN("CS.Present.Chain");
			globals::features::upscaling.NotePresentInputs();
			auto& hdr = globals::features::hdrDisplay;
			{
				ZoneScopedN("CS.Present.Overlay");
				globals::menu->DrawOverlay();
			}
			// With HDR on, only the composite writes the back buffer, also in a window that is unfocused, minimized or being resized.
			if (hdr.UsesDeferredPresentComposite())
				hdr.ApplyHDR();
			retval = EndFrameAndPresent(This, SyncInterval, Flags);
		}

		const bool presentSucceeded = SUCCEEDED(retval);
		{
			ZoneScopedN("CS.Present.SurfaceState");
			streamline->CaptureDLSSGPresentState();
		}

		// What the graph submitted before the present is on its way to the device: the points a mid-frame producer may wait for.
		if (presentSucceeded)
			RenderGraphRuntime::Get().SealPresented();
		// Every anchor of the frame has run, so the frame's uploaded constants can retire.
		RenderGraph::Engine::Constants::EndFrame();

		// Not in the overlay's draw path: hiding the overlay would later count the whole hidden time as one frame.
		{
			ZoneScopedN("CS.Present.Metrics");
			globals::features::performanceOverlay.UpdateMetrics();
		}

		// After Present: frameCount and every feature's Reset (DCLF's EndFrame among them) belong to the frame just presented.
		{
			ZoneScopedN("CS.Present.Reset");
			FrameTiming::RegisterThread(FrameTiming::Thread::Render);
			globals::state->Reset();
		}

		FrameRecorder::OnPresentEnd();

		// After the frame's last epoch, the overlay's, and before the trace takes the frames.
		GpuTimingSource::OnPresent();
		GpuCounters::OnPresentEnd();

		return retval;
	}

	/** @brief Commits the UI stage, the frame's last, and presents, or holds the present. */
	static HRESULT EndFrameAndPresent(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		ZoneScopedN("CS.Present.NativeWait");
		(void)FrameAnchors::TapPoint(RenderGraph::Frame::SegmentId::Ui);
		FrameAnchors::BeforeGpuWork("the present");
		// After the UI stage's submission, overlay included, so a screenshot copies the picture the present shows.
		globals::features::screenshotFeature.ProcessCaptureRequest();
		RenderGraphRuntime::Get().ServiceFrameEnd();
		// What plugins' draws need of a present, also of one that is held. CS's ImGui frame draws their finished pictures.
		RenderGraph::Engine::Tripwire::ForeignDraws::AtPresent();
		HRESULT presented = S_OK;
		if (DrawcallLimitFix::PresentsHeld() && !globals::features::upscaling.IsFrameGenerationActive()) {
			// A load without a loading menu: the previous frame stays on screen until Drawcall Limit Fix draws the new objects.
			// Not with frame generation, which presents itself.
			RenderGraph::Engine::Native::Presentation::Get().Hold();
		} else {
			presented = PresentNow(a_swapChain, a_syncInterval, a_flags);
		}
		// Driver memory waits for a present to be freed, also for one that is held. A present the render thread did not make (a menu's, a
		// loading screen's) frees some here.
		RenderGraph::Engine::Native::FreeSlice::AfterPresent(!RenderGraph::Engine::Native::RenderThread::InRoutedRender());
		return presented;
	}

	static HRESULT PresentNow(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		if (RenderGraph::Engine::Native::PluginPresents::PassesHooks()) {
			// Other plugins' hooks run on the game thread, so this present goes past them.
			RenderGraph::Engine::Native::PluginPresents::NotePresent();
			return RenderGraph::Engine::Native::Presentation::Get().Present(a_syncInterval, a_flags);
		}
		// The plugin's hook may also draw from its PostDisplay hooks, on the main thread.
		const auto serial = RenderGraph::Engine::Tripwire::ForeignDraws::SerializeForeignHook(reinterpret_cast<const void*>(func.address()));
		return func(a_swapChain, a_syncInterval, a_flags);
	}

	/** @brief Calls the hooks other plugins set before CS's, then the swap chain's own Present. */
	static HRESULT WINAPI PresentBelow(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		return func(a_swapChain, a_syncInterval, a_flags);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

decltype(&CreateDXGIFactory) ptrCreateDXGIFactory;

/**
 * @brief Turns exclusive fullscreen off when the engine's adapter has no monitor.
 *
 * In fullscreen the engine asks the adapter's first output for its display modes without checking that there is one, and crashes.
 * Wrappers such as OptiScaler can leave an adapter without outputs, as can laptops whose screen is wired to the other GPU.
 */
static void LeaveFullscreenWithoutOutput(IDXGIFactory* a_factory)
{
	auto* renderer = CS_ENGINE_READ(Renderer, RE::BSGraphics::Renderer::GetSingleton());
	if (!renderer)
		return;
	auto& data = renderer->GetRuntimeData();
	if (!data.fullScreen)
		return;

	winrt::com_ptr<IDXGIAdapter> adapter;
	if (FAILED(a_factory->EnumAdapters(data.uiAdapter, adapter.put())) || !adapter)
		return;
	winrt::com_ptr<IDXGIOutput> output;
	const HRESULT hr = adapter->EnumOutputs(0, output.put());
	if (SUCCEEDED(hr) && output)
		return;

	DXGI_ADAPTER_DESC desc{};
	adapter->GetDesc(&desc);
	logger::warn(
		"[Display] Adapter {} ({}) reports no monitor (0x{:08X}): starting borderless instead of fullscreen, which would crash. "
		"A dxgi.dll in the game folder, such as OptiScaler's, can cause this",
		data.uiAdapter, Util::WStringToString(desc.Description), static_cast<std::uint32_t>(hr));
	data.fullScreen = false;

	// The engine has already made its window, with a title bar unless bBorderless is set. Remove it and keep the client size.
	auto& window = data.renderWindows[0];
	const auto hwnd = reinterpret_cast<HWND>(window.hWnd);
	const auto style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
	if (!hwnd || (style & WS_CAPTION) != WS_CAPTION)
		return;
	RECT frame{};
	::AdjustWindowRect(&frame, WS_CAPTION, FALSE);
	window.windowWidth -= frame.right - frame.left;
	window.windowHeight -= frame.bottom - frame.top;
	data.borderlessDisplay = true;
	::SetWindowLongPtrW(hwnd, GWL_STYLE, (style & ~static_cast<LONG_PTR>(WS_CAPTION)) | WS_POPUP);
	::SetWindowPos(hwnd, nullptr, window.windowX, window.windowY, window.windowWidth, window.windowHeight,
		SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

/** @brief Logs the CPU, and the GPUs in the order the game numbers them, so a log shows which one its adapter setting names. */
static void LogAdapters(IDXGIFactory* a_factory)
{
	logger::info("[Display] CPU: {}", Util::SystemInfo::CpuName());
	winrt::com_ptr<IDXGIAdapter> adapter;
	for (UINT i = 0; SUCCEEDED(a_factory->EnumAdapters(i, adapter.put())) && adapter; ++i) {
		DXGI_ADAPTER_DESC desc{};
		adapter->GetDesc(&desc);
		logger::info("[Display] GPU {}: {} ({} MB)", i, Util::WStringToString(desc.Description), desc.DedicatedVideoMemory >> 20);
		adapter = nullptr;
	}
}

/** @brief The game's only call is in its device creation, which reads the adapter and the fullscreen setting after it. */
HRESULT WINAPI hk_CreateDXGIFactory(REFIID, void** ppFactory)
{
	const HRESULT hr = ptrCreateDXGIFactory(__uuidof(IDXGIFactory4), ppFactory);
	if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
		auto* factory = static_cast<IDXGIFactory4*>(*ppFactory);
		LogAdapters(factory);
		LeaveFullscreenWithoutOutput(factory);
	}
	return hr;
}

HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(
	IDXGIAdapter* pAdapter,
	D3D_DRIVER_TYPE,
	HMODULE,
	UINT,
	const D3D_FEATURE_LEVEL*,
	UINT,
	UINT,
	DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
	IDXGISwapChain** ppSwapChain,
	ID3D11Device** ppDevice,
	D3D_FEATURE_LEVEL* pFeatureLevel,
	ID3D11DeviceContext** ppImmediateContext)
{
	RenderGraph::Engine::Native::NoteDeviceCreationCaller(_ReturnAddress());
	DXGI_ADAPTER_DESC adapterDesc;
	pAdapter->GetDesc(&adapterDesc);
	globals::state->SetAdapterDescription(adapterDesc.Description);

	logger::info("[Display] The game creates its device on {}", Util::WStringToString(adapterDesc.Description));

	if (globals::features::hdrDisplay.loaded) {
		logger::info("[HDR] Upgrading swap chain format from {} to R10G10B10A2_UNORM", static_cast<int>(pSwapChainDesc->BufferDesc.Format));
		pSwapChainDesc->BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
	}

	if (globals::features::upscaling.loaded) {
		auto refreshRate = Upscaling::GetRefreshRate(pSwapChainDesc->OutputWindow);
		if (refreshRate < 1.0) {
			logger::warn("[Upscaling] Windows gave no refresh rate for the display; 60 Hz is used until it does");
			refreshRate = 60.0;
		}
		globals::features::upscaling.refreshRate = refreshRate;
	}

	// There is no D3D11 device: BasicRHI's device and ORG's swap chain, with tripwire handles for the engine.
	return RenderGraph::Engine::Native::CreateDeviceAndSwapChain(pAdapter, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
}

struct ID3D11Device_CreateVertexShader
{
	static HRESULT thunk(ID3D11Device* This, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader)
	{
		// The handle judges the plugin that called, not this detour (ForeignDraws).
		const RenderGraph::Engine::Tripwire::ForeignDraws::OuterCaller outer(_ReturnAddress());
		HRESULT hr = func(This, pShaderBytecode, BytecodeLength, pClassLinkage, ppVertexShader);

		if (SUCCEEDED(hr))
			RegisterShaderBytecode(ppVertexShader ? *ppVertexShader : nullptr, pShaderBytecode, BytecodeLength);

		return hr;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct ID3D11Device_CreatePixelShader
{
	static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader)
	{
		// The handle judges the plugin that called, not this detour (ForeignDraws).
		const RenderGraph::Engine::Tripwire::ForeignDraws::OuterCaller outer(_ReturnAddress());
		HRESULT hr = func(This, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);

		if (SUCCEEDED(hr))
			RegisterShaderBytecode(ppPixelShader ? *ppPixelShader : nullptr, pShaderBytecode, BytecodeLength);

		return hr;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Nulls the output buffer on failure like the native runtime; RenderDoc leaves it untouched and the game uses it unchecked (e.g. zero-triangle skin partitions). */
struct ID3D11Device_CreateBuffer
{
	static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, const D3D11_BUFFER_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Buffer** ppBuffer)
	{
		// The handle judges the plugin that called, not this detour (ForeignDraws).
		const RenderGraph::Engine::Tripwire::ForeignDraws::OuterCaller outer(_ReturnAddress());
		const HRESULT hr = func(This, pDesc, pInitialData, ppBuffer);
		if (FAILED(hr) && ppBuffer)
			*ppBuffer = nullptr;
		return hr;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSShaderRenderTargets_Create
{
	/**
	 * @brief Calls the original render target creation function and reinitializes global rendering state.
	 *
	 * Invokes the original function, then reinitializes global state and performs necessary setup for rendering targets.
	 */
	static void thunk()
	{
		// DeclareSet checking native resize sizes: the engine's set alone, recording sizes only.
		if (RenderGraph::Engine::Targets::Probing())
			return func();
		if (globals::features::hdrDisplay.loaded)
			globals::features::hdrDisplay.PreCreateRenderTargets();
		func();
		RenderGraph::Engine::Targets::OnEngineSet();
		globals::ReInit();
		globals::state->Setup();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Whether the input event chain holds a mouse wheel button event. */
static bool HasMouseWheelEvent(const RE::InputEvent* a_event)
{
	for (; a_event; a_event = a_event->next) {
		const auto* button = a_event->AsButtonEvent();
		if (button && button->GetDevice() == RE::INPUT_DEVICE::kMouse) {
			const auto code = button->GetIDCode();
			if (code == RE::BSWin32MouseDevice::Key::kWheelUp || code == RE::BSWin32MouseDevice::Key::kWheelDown)
				return true;
		}
	}
	return false;
}

/** @brief Links a poll's gamepad events to a list of their own, and the poll's list together again at the end. */
struct GamepadEvents
{
	explicit GamepadEvents(RE::InputEvent* a_events)
	{
		for (auto* event = a_events; event; event = event->next)
			all.push_back(event);
		auto** link = &first;
		for (auto* event : all)
			if (event->GetDevice() == RE::INPUT_DEVICE::kGamepad)
				link = &(*link = event)->next;
		*link = nullptr;
	}
	~GamepadEvents()
	{
		for (std::size_t i = 0; i < all.size(); ++i)
			all[i]->next = i + 1 < all.size() ? all[i + 1] : nullptr;
	}
	GamepadEvents(const GamepadEvents&) = delete;
	GamepadEvents& operator=(const GamepadEvents&) = delete;

	RE::InputEvent* first = nullptr;

private:
	std::vector<RE::InputEvent*> all;
};

/**
 * @brief The engine's buffered DirectInput read. When GetDeviceData fails, as when the window loses the foreground after Acquire, the
 * count stays at the full buffer size, and the device polls index their key arrays with garbage scan codes. A failed read reads nothing.
 */
struct DirectInput_ReadBuffered
{
	static std::int32_t thunk(void* a_input, void* a_device, std::uint32_t* a_count, void* a_records)
	{
		const std::int32_t result = func(a_input, a_device, a_count, a_records);
		if (result < 0 && a_count)
			*a_count = 0;
		return result;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSInputDeviceManager_PollInputDevices
{
	static void thunk(RE::BSTEventSource<RE::InputEvent*>* a_dispatcher, RE::InputEvent* const* a_events)
	{
		{
			auto& upscaling = globals::features::upscaling;
			const auto pacing = upscaling.PublishedPacing();
			const bool wantReflex = pacing.reflex;
			// One limiter: Reflex also takes the cap of the engine's lock or SSE Display Tweaks. It is in rendered frames, and DLSS-G's
			// limit is on presented ones, so it is multiplied there.
			const double externalFpsLimit = ExternalLimits::RenderedFrameRateLimit() * pacing.externalLimitFactor;
			const double renderedFpsLimit = ExternalLimits::Tighter(pacing.renderedLimit, externalFpsLimit);
			// Reflex limits the frame rate even with its low-latency mode off (sl_reflex.h). It sleeps before simulation; a limiter
			// that waits after the present paces nothing, and a second one beside it causes spikes.
			// On the render thread CS's limiter paces whenever Reflex is off.
			const bool limiter = RenderGraph::Engine::Native::FrameLimiter::On() && RenderGraph::Engine::Native::RenderThread::Running();
			const bool reflexHolds = !limiter || (wantReflex && Streamline::GetSingleton()->IsReflexSupported());
			if (limiter)
				RenderGraph::Engine::Native::FrameLimiter::SetLimit(renderedFpsLimit);
			const uint32_t reflexLimitUs = reflexHolds && renderedFpsLimit > 0.0 ?
			                                   static_cast<uint32_t>(std::lround(1000000.0 / renderedFpsLimit)) :
			                                   0u;
			Streamline::GetSingleton()->UpdateReflex(wantReflex, wantReflex && upscaling.settings.reflexLowLatencyBoost, upscaling.settings.reflexUseMarkersToOptimize,
				reflexLimitUs);
			Streamline::GetSingleton()->SetPCLMarker(Streamline::PclMarker::SimulationStart);
		}

		FrameTiming::RegisterThread(FrameTiming::Thread::Main);

		auto menu = globals::menu;

		if (a_events) {
			if (auto* inputManager = RE::BSInputDeviceManager::GetSingleton()) {
				if (const auto* mouse = inputManager->GetMouse(); mouse && HasMouseWheelEvent(*a_events))
					menu->RecordDirectInputWheelDelta(mouse->GetRuntimeData().dInputNextState.z);
			}
			menu->ProcessInputEvents(a_events);
		}

		// The UI's game-side writes (vanity camera, keyboard reset after a focus change), here on the game thread.
		menu->UpdateGameSide();

		// An open menu keeps every device but the gamepad; during active flying preview, let input reach the game for movement/camera.
		// The UI state is what the last ImGui frame published, so the ImGui frame may run on another thread.
		const bool held = menu->SwallowsGameInput() && !menu->PreviewFliesPublished();
		Input::PollRecord::OnPoll(a_events ? *a_events : nullptr, held);
		if (held) {
			GamepadEvents gamepad(a_events ? *a_events : nullptr);
			func(a_dispatcher, &gamepad.first);
			CameraLatency::LateLook::OnPollLookOwner(true);
			// Also without a stick event. Untold, the look would take all of the stick's movement at the next poll.
			CameraLatency::LateLook::OnPollDispatched(&gamepad.first);
			return;
		}

		func(a_dispatcher, a_events);
		CameraLatency::LateLook::OnPollLookOwner(false);
		CameraLatency::LateLook::OnPollDispatched(a_events);
		globals::features::screenshotFeature.SuppressVanillaMultiScreenshot();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

namespace Hooks
{
	std::uintptr_t InputDispatchSite()
	{
		return REL::RelocationID(67315, 68617).address() + 0x7B;
	}

	std::uintptr_t InputDispatchNext()
	{
		return BSInputDeviceManager_PollInputDevices::func.address();
	}

	struct BSGraphics_Renderer_Init_InitD3D
	{
		static void thunk()
		{
			RenderGraph::Engine::Native::BeforeInitD3D(_ReturnAddress(), reinterpret_cast<const void*>(func.address()));

			// Detour the pre-call Present so plugins hooking it during this call run before our HDR composite.
			const auto swapChain = CS_ENGINE_READ(Renderer, RE::BSGraphics::Renderer::GetSingleton())->GetRuntimeData().renderWindows->swapChain;
			const auto originalPresent = (*reinterpret_cast<std::uintptr_t**>(swapChain))[8];

			logger::info("Calling original Init3D");

			func();

			RenderGraph::Engine::Native::AfterInitD3D();

			logger::info("Accessing render device information");
			globals::ReInit();

			if (auto* device = globals::d3d::device) {
				void* firstVFunc = (*reinterpret_cast<void***>(device))[0];
				if (const auto path = Util::ModulePath(Util::ModuleAt(firstVFunc)); !path.empty())
					logger::info("D3D11 device implemented by {}", stl::utf16_to_utf8(path).value_or("<unknown>"s));
			}

			logger::info("Detouring virtual function tables");
			RenderGraph::Engine::Native::PluginPresents::BeforeHook(originalPresent);
			stl::detour_vfunc<8, IDXGISwapChain_Present>(globals::d3d::swapChain, originalPresent);
			RenderGraph::Engine::Native::PluginPresents::Install(globals::d3d::swapChain, originalPresent, &IDXGISwapChain_Present::thunk, &IDXGISwapChain_Present::PresentBelow);

			auto shaderCache = globals::shaderCache;
			if (shaderCache->IsDump()) {
				stl::detour_vfunc<12, ID3D11Device_CreateVertexShader>(globals::d3d::device);
				stl::detour_vfunc<15, ID3D11Device_CreatePixelShader>(globals::d3d::device);
			}

			if (RenderDoc::IsLoaded())
				stl::detour_vfunc<3, ID3D11Device_CreateBuffer>(globals::d3d::device);
			RenderGraph::Engine::Buffers::InstallDeviceHooks(globals::d3d::device);

			globals::menu->Init();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct WndProcHandler_Hook
	{
		static LRESULT thunk(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam)
		{
			if (const auto answer = Input::CursorGate::HandleMessage(a_hwnd, a_msg, a_wParam, a_lParam))
				return *answer;
			if (HardwareCursor::HandleMessage(a_hwnd, a_msg, a_wParam, a_lParam))
				return TRUE;
			auto menu = globals::menu;
			// Windows does not count a controller as input, so keep the screen on while the game has focus.
			if (a_msg == WM_ACTIVATEAPP)
				(void)SetThreadExecutionState(a_wParam ? ES_CONTINUOUS | ES_DISPLAY_REQUIRED : ES_CONTINUOUS);
			if ((a_msg == WM_KILLFOCUS || a_msg == WM_SETFOCUS) && menu->initialized) {
				menu->focusChanged = true;
			}
			// Only update atomics from the window thread; SL/FFX calls stay on the render thread.
			switch (a_msg) {
			case WM_ACTIVATEAPP:
				Vram::BlockTrim::NotifyFocus(a_wParam != FALSE);
				break;
			case WM_ACTIVATE:
				Vram::BlockTrim::NotifyFocus(LOWORD(a_wParam) != WA_INACTIVE);
				break;
			case WM_SETFOCUS:
				Vram::BlockTrim::NotifyFocus(true);
				break;
			case WM_KILLFOCUS:
				Vram::BlockTrim::NotifyFocus(false);
				break;
			case WM_DISPLAYCHANGE:
				// Windows' HDR switch sends it too.
				RenderGraph::Engine::Native::Presentation::Get().NoteOutputChanged();
				break;
			case WM_WINDOWPOSCHANGED:
				{
					static HMONITOR s_monitor = nullptr;
					if (const HMONITOR monitor = ::MonitorFromWindow(a_hwnd, MONITOR_DEFAULTTONEAREST); std::exchange(s_monitor, monitor) != monitor)
						RenderGraph::Engine::Native::Presentation::Get().NoteOutputChanged();
				}
				break;
			case WM_ENTERSIZEMOVE:
				Upscaling::NotifyWindowModifying(true);
				break;
			case WM_EXITSIZEMOVE:
				Upscaling::NotifyWindowModifying(false);
				break;
			}
			if (a_msg == WM_CLOSE) {
				GameExit::WindowCloses();
			} else if (a_msg == WM_ENDSESSION && a_wParam) {
				// Windows shuts down or signs out, and ends the process soon after.
				GameExit::WindowsEnds();
			}
			// The game's sizes are in pixels, so the window keeps its own at another display scaling. AE would resize it.
			if (a_msg == WM_DPICHANGED)
				return 0;
			return func(a_hwnd, a_msg, a_wParam, a_lParam);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief The engine's WindowProc asking the renderer for a new client size. The engine's resize never runs: the game thread writes
	 * the new size for game code, and the render side resizes CS's resources from the snapshot's event.
	 */
	struct WindowProc_RequestWindowResize
	{
		static void thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t, std::uint32_t)
		{
			RenderGraph::Engine::Native::RenderThread::NoteWindowResize(a_renderer);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RegisterClassA_Hook
	{
		static ATOM thunk(WNDCLASSA* a_wndClass)
		{
			WndProcHandler_Hook::func = reinterpret_cast<uintptr_t>(a_wndClass->lpfnWndProc);
			a_wndClass->lpfnWndProc = &WndProcHandler_Hook::thunk;

			return func(a_wndClass);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_Main
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			// Modify in place and restore so chained hooks keep a stable pointer.
			const auto saved = *a_properties;
			globals::state->ModifyRenderTarget(a_target, *a_properties);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// The SAO composite reads the scene from kSNOW_SWAP, a copy of kMAIN. The engine makes it with 8 bits.
	struct CreateRenderTarget_SnowSwap
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			const auto saved = *a_properties;
			a_properties->format.set(RE::BSGraphics::Format::kR16G16B16A16_FLOAT);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// The deferred composite writes the normals through a UAV. The SAO and reflection steps read them.
	struct CreateRenderTarget_Normals
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			const auto saved = *a_properties;
			globals::state->ModifyRenderTarget(a_target, *a_properties);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_NormalsSwap
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			const auto saved = *a_properties;
			globals::state->ModifyRenderTarget(a_target, *a_properties);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_MotionVectors
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			const auto saved = *a_properties;
			globals::state->ModifyRenderTarget(a_target, *a_properties);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_RefractionNormals
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			const auto saved = *a_properties;
			a_properties->copyable = true;
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_UnderwaterMask
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			const auto saved = *a_properties;
			a_properties->copyable = true;
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateDepthStencil_PrecipitationMask
	{
		static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::DepthStencilTargetProperties* a_properties)
		{
			a_properties->use16BitsDepth = true;
			a_properties->stencil = false;
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateCubemapRenderTarget_Reflections
	{
		static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::CubeMapRenderTargetProperties* a_properties)
		{
			a_properties->height = 256;
			a_properties->width = 256;
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateDepthStencil_Reflections
	{
		static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::DepthStencilTargetProperties* a_properties)
		{
			a_properties->height = 256;
			a_properties->width = 256;
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Sky Reflection Fix
	struct TESWaterReflections_Update_Actor_GetLOSPosition
	{
		static RE::NiPoint3* thunk(RE::PlayerCharacter* a_player, RE::NiPoint3* a_target, int unk1, float unk2)
		{
			auto ret = func(a_player, a_target, unk1, unk2);

			auto camera = CS_ENGINE_READ(Camera, RE::PlayerCamera::GetSingleton());
			ret->x = camera->cameraRoot->world.translate.x;
			ret->y = camera->cameraRoot->world.translate.y;
			ret->z = camera->cameraRoot->world.translate.z;

			return ret;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Main_Update
	{
		static void thunk(RE::Main* a_this, float a2)
		{
			func(a_this, a2);
#ifdef TRACY_ENABLE
			FrameMark;
#endif
			// The main loop ends after this update. A quit from the menu or the console sends no WM_CLOSE, and the process can end without
			// its exit handlers.
			if (a_this->GetRuntimeData().quitGame)
				GameExit::LoopEnds();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSImageSpace_Init_IBLF
	{
		static void thunk(char* a1,
			void* a2,
			void* a3,
			void* a4,
			void* a5,
			void* a6,
			void* a7)
		{
			auto* enableIBLF = reinterpret_cast<bool*>(REL::RelocationID(513510, 391362).address());
			*enableIBLF = false;

			func(a1, a2, a3, a4, a5, a6, a7);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Installs the hooks into the engine's frame, input, render target creation and window procedure. */
	void Install()
	{
		logger::info("Hooking BSImageSpace::Init::IBLF");
		stl::detour_thunk<BSImageSpace_Init_IBLF>(REL::RelocationID(100480, 107198));

		// This input hook also drives per-frame Reflex update (see BSInputDeviceManager_PollInputDevices::thunk).
		logger::info("Hooking BSInputDeviceManager::PollInputDevices");
		stl::write_thunk_call<BSInputDeviceManager_PollInputDevices>(InputDispatchSite());
		stl::detour_thunk<DirectInput_ReadBuffered>(REL::RelocationID(67376, 68678));

		logger::info("Hooking BSShader::LoadShaders");
		stl::detour_thunk<BSShader_LoadShaders>(REL::RelocationID(101339, 108326));

		RenderGraph::Engine::InstallGameHooks();

		logger::info("Hooking BSGraphics::Renderer::InitD3D");
		stl::write_thunk_call<BSGraphics_Renderer_Init_InitD3D>(REL::RelocationID(75595, 77226).address() + REL::Relocate(0x50, 0x2BC));

		logger::info("Hooking WndProcHandler");
		stl::write_thunk_call<RegisterClassA_Hook, 6>(REL::VariantID(75591, 77226, 0xDC4B90).address() + REL::VariantOffset(0x8E, 0x15C, 0x99).offset());
		logger::info("Hooking WindowProc's window resize request (a snapshot event)");
		stl::write_thunk_call<WindowProc_RequestWindowResize>(REL::RelocationID(35635, 36649).address() + REL::Relocate(0xA1, 0xA5));

		logger::info("Hooking BSShaderRenderTargets::Create");
		stl::detour_thunk<BSShaderRenderTargets_Create>(REL::RelocationID(100458, 107175));

		logger::info("Hooking BSShaderRenderTargets::Create::CreateRenderTarget(s)");
		stl::write_thunk_call<CreateRenderTarget_Main>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x3F0, 0x3F3));
		stl::write_thunk_call<CreateRenderTarget_SnowSwap>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x41C, 0x41F));
		stl::write_thunk_call<CreateRenderTarget_Normals>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x458, 0x45B));
		stl::write_thunk_call<CreateRenderTarget_NormalsSwap>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x46B, 0x46E));
		stl::write_thunk_call<CreateRenderTarget_MotionVectors>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x4F0, 0x4EF));

		stl::write_thunk_call<CreateRenderTarget_RefractionNormals>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x503, 0x502));
		stl::write_thunk_call<CreateRenderTarget_UnderwaterMask>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xB19, 0xB19));

		stl::write_thunk_call<CreateDepthStencil_PrecipitationMask>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x1245, 0x123B));
		stl::write_thunk_call<CreateCubemapRenderTarget_Reflections>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xA25, 0xA25));
		stl::write_thunk_call<CreateDepthStencil_Reflections>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xA59, 0xA59));

		stl::write_thunk_call<Main_Update>(REL::RelocationID(35551, 36544).address() + REL::Relocate(0x11F, 0x160));

		Snapshot::InstallHooks();
		RenderGraph::Engine::Tripwire::ForeignDraws::Install();
		// The features first: Scene Manager writes its waiting save before the CS Editor looks for unsaved changes.
		Util::FormReload::Install(&Simulation::Lane::JoinTail);
		Util::FormReload::Register({ .name = "features",
			.drop = [] { Feature::ForEachLoadedFeature("FormsUnloading", [](Feature* feature) { feature->FormsUnloading(); }); },
			.reload = [] { Feature::ForEachLoadedFeature("FormsReloaded", [](Feature* feature) { feature->FormsReloaded(); }); } });
		GameThread::Install();
		// The game view the menus read. Scene settings use it without the CS Editor too.
		EditorWindow::InstallGameTick();

		LegacyGraphicsCompatibility::Install();

		logger::info("Hooking TESWaterReflections::Update_Actor::GetLOSPosition for Sky Reflection Fix");
		stl::write_thunk_call<TESWaterReflections_Update_Actor_GetLOSPosition>(REL::RelocationID(31373, 32160).address() + REL::Relocate(0x1AD, 0x1CA));

		logger::info("Hooking weather extensions");
		stl::detour_thunk<WeatherExtensions::Precipitation_Restore>(REL::RelocationID(25640, 26181));
		stl::detour_thunk<WeatherExtensions::Sky_UpdateColors>(REL::RelocationID(25686, 26233));
		stl::detour_thunk<WeatherExtensions::Sky_UpdateWeather>(REL::RelocationID(25684, 26231));
		stl::detour_thunk<WeatherExtensions::Sky_SetDirectionalAmbientColors>(REL::RelocationID(98989, 105643));

		logger::info("Hooking BSGrassShaderProperty's constructor");
		stl::write_thunk_call<GrassExtensions::BSGrassShaderProperty_ctor>(REL::RelocationID(15214, 15383).address() + Util::VersionedRelocation::Select(0x45B, 0x4F5, 0x4FD));
	}

	void InstallEarlyHooks()
	{
		// Before the game makes its window, which takes the focus and confines the cursor as it opens.
		Input::CursorGate::Install();

		// Has to come before device creation: armed later, Aftermath silently collects nothing.
		Aftermath::Enable();

		RenderGraph::Engine::Native::CheckStartup();
		logger::info("Hooking D3D11CreateDeviceAndSwapChain");
		SKSE::PatchIAT(hk_D3D11CreateDeviceAndSwapChain, "d3d11.dll", "D3D11CreateDeviceAndSwapChain");
		// The IAT patch alone does not survive RenderDoc; see RedirectImportCallSites.
		Util::RedirectImportCallSites(::GetModuleHandleW(nullptr), "d3d11.dll", "D3D11CreateDeviceAndSwapChain",
			reinterpret_cast<void*>(&hk_D3D11CreateDeviceAndSwapChain));

		logger::info("Hooking CreateDXGIFactory");
		*(uintptr_t*)&ptrCreateDXGIFactory = SKSE::PatchIAT(hk_CreateDXGIFactory, "dxgi.dll", "CreateDXGIFactory");
		Util::RedirectImportCallSites(::GetModuleHandleW(nullptr), "dxgi.dll", "CreateDXGIFactory",
			reinterpret_cast<void*>(&hk_CreateDXGIFactory));
	}
}
