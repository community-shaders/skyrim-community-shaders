#include "Hooks.h"
#include "Snapshot/Holders.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Features/Upscaling/ExternalLimits.h"
#include "GpuFrameTimer.h"
#include "Snapshot/EngineReads.h"

#include "CSEditor/EditorWindow.h"
#include "GpuEventTimers.h"
#include "HangWatchdog.h"
#include "I18n/I18n.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Flush/Flush.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Pipeline/EngineHooks.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Textures/EngineTextures.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/GuestDevice.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/GpuTimingSource.h"
#include "RenderGraph/Mode.h"
#include "ShaderTools/BSShaderHooks.h"
#include "ShaderTools/LegacyGraphicsCompatibility.h"
#include "Simulation/Lane/Lane.h"
#include "StallProbe.h"
#include "Testing/Testing.h"
#include "Utils/ExternalEmittance.h"
#include "Utils/GameThread.h"
#include "Utils/NativeHooks.h"
#include "Utils/Runtime.h"
#include "Utils/Switches.h"
#include "Utils/VersionedRelocation.h"
#include <intrin.h>

#include "Aftermath.h"
#include "D3DX9MathUpgrade.h"
#include "Diagnostics/Sections/Recovery.h"
#include "DxvkLoader.h"
#include "EngineFix.h"
#include "Feature.h"
#include "Globals.h"
#include "Menu.h"
#include "Input/CursorGate.h"
#include "Menu/HardwareCursor.h"
#include "RenderGraph/Native/FreeSlice.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "RenderGraph/Native/RenderThread.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Util.h"
#include "Utils/ShaderDescriptor.h"
#include "VanillaBinding.h"

#include "CSEditor/SceneManager/WeatherTransition.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/Effects11.h"
#include "Features/ExtendedHorizon.h"
#include "Features/GrassLighting.h"
#include "Features/GrassOptimizations.h"
#include "Features/HDRDisplay.h"
#include "Features/InteriorSun.h"
#include "Features/LightLimitFix.h"
#include "Features/PostProcessing.h"
#include "Features/ProceduralAurora.h"
#include "Features/RealRain.h"
#include "Features/RemoteControl/FrameRecorder.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "Features/RenderDoc.h"
#include "Features/ScreenshotFeature.h"
#include "Features/Skin.h"
#include "Features/SkySync.h"
#include "Features/Upscaling.h"
#include "Features/PerformanceOverlay.h"
#include "Features/Upscaling/DXVKInterop.h"
#include "Features/Upscaling/FramePresenter.h"
#include "Features/Upscaling/Streamline.h"
#include "Features/VolumetricLighting.h"
#include "Features/WindFeature.h"
#include "Features/VolumetricLighting/ORGVolumetricLighting.h"
#include "RenderGraph/FrameAnchors.h"
#include "EnginePorts/Bink/Bink.h"
#include "EnginePorts/LoadingScreen/LoadingScreen.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/TonemapAnchor.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/ImportCallSites.h"
#include "Vram/BlockTrim.h"
#include "Vram/Debug.h"
#include "Vram/VramLedger.h"
#include "TextureStreaming/Census.h"
#include "TextureStreaming/Streamer.h"
#include "Snapshot/Publication.h"
#include "Utils/FrameTiming.h"

#include <intrin.h>
#include <xmmintrin.h>
#include <unordered_map>

namespace
{
	using ShaderBytecode = std::vector<std::uint8_t>;

	std::unordered_map<void*, std::shared_ptr<const ShaderBytecode>> ShaderBytecodeMap;
	std::mutex ShaderBytecodeMutex;
	[[maybe_unused]] const bool g_shaderBytecodeHolders = Snapshot::Holders::Register({ .name = "Hooks.ShaderBytecode", .bound = Snapshot::Holders::Bound::Process,
		.side = Snapshot::Holders::Side::Any,
		.count = [] {
			std::scoped_lock lock(ShaderBytecodeMutex);
			Snapshot::Holders::Count count{ .items = ShaderBytecodeMap.size() };
			for (const auto& [shader, bytecode] : ShaderBytecodeMap)
				count.bytes += bytecode ? bytecode->size() : 0;
			return count;
		},
		.limit = "unbounded, on the D3D11 path only: one per engine shader ever created, keyed by its raw pointer", .holds = "a copy of an engine shader's bytecode" });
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
		NativeHooks::Fired<BSShader_LoadShaders>();
		func(shader, stream);

		auto state = globals::state;
		auto shaderCache = globals::shaderCache;
		// The engine draw families' ORG stages for every descriptor the engine loaded, in CS's lookup form, whatever CS's own precompile
		// below does (with background compilation it compiles nothing here): the sky, water, screen blood and shadow mask programs exist
		// before their first draw (DrawcallLimitFix::PrecompileFamilyStages).
		// DCLF's Lighting and Utility stages too, when CS's own precompile below makes no compile task to hand them over.
		const bool csPrecompiles = shaderCache->IsDiskCache() && !shaderCache->backgroundCompilation;
		for (const auto& entry : shader->vertexShaders) {
			auto vertexDescriptor = entry->id;
			auto pixelDescriptor = entry->id;
			NormalizeLegacyUtilityDescriptors(*shader, vertexDescriptor, pixelDescriptor);
			state->ModifyShaderLookup(*shader, vertexDescriptor, pixelDescriptor);
			DrawcallLimitFix::PrecompileFamilyStages(*shader, false, vertexDescriptor);
			if (!csPrecompiles)
				DrawcallLimitFix::QueueProgramStages(*shader, false, vertexDescriptor);
		}
		for (const auto& entry : shader->pixelShaders) {
			for (const bool deferred : { false, true }) {
				auto vertexDescriptor = entry->id;
				auto pixelDescriptor = entry->id;
				NormalizeLegacyUtilityDescriptors(*shader, vertexDescriptor, pixelDescriptor);
				state->ModifyShaderLookup(*shader, vertexDescriptor, pixelDescriptor, deferred);
				DrawcallLimitFix::PrecompileFamilyStages(*shader, true, pixelDescriptor);
				if (!csPrecompiles)
					DrawcallLimitFix::QueueProgramStages(*shader, true, pixelDescriptor);
			}
		}
		// The shadow, occlusion and refraction techniques DCLF composes, which the engine never loads (ShaderPrograms::PrecompileDerivedStages).
		if (shader->shaderType.get() == RE::BSShader::Type::Utility)
			DrawcallLimitFix::PrecompileDerivedStages(*shader);
		if ((shaderCache->IsDiskCache() && !shaderCache->backgroundCompilation) || shaderCache->IsDump()) {
			if (shaderCache->IsDiskCache() && !shaderCache->backgroundCompilation) {
				Feature::ForEachLoadedFeature("GenerateShaderPermutations", [shader](Feature* feature) {
					feature->GenerateShaderPermutations(shader);
				});
				EngineFix::GenerateAllShaderPermutations(shader);
			}

			for (const auto& entry : shader->vertexShaders) {
				if (entry->shader && shaderCache->IsDump()) {
					if (const auto bytecode = GetShaderBytecode(RenderGraph::Engine::Tripwire::Unwrap(reinterpret_cast<IUnknown*>(entry->shader)))) {
						DumpShader(shader, entry, std::span(*bytecode));
					} else {
						logger::warn("No captured bytecode for vertex shader {} descriptor {:X}", shader->fxpFilename ? shader->fxpFilename : "Unknown", entry->id);
					}
				}
				auto vertexShaderDesriptor = entry->id;
				auto pixelShaderDescriptor = entry->id;
				NormalizeLegacyUtilityDescriptors(*shader, vertexShaderDesriptor, pixelShaderDescriptor);
				state->ModifyShaderLookup(*shader, vertexShaderDesriptor, pixelShaderDescriptor);
				shaderCache->GetVertexShader(*shader, vertexShaderDesriptor, true);
			}
			for (const auto& entry : shader->pixelShaders) {
				if (entry->shader && shaderCache->IsDump()) {
					if (const auto bytecode = GetShaderBytecode(RenderGraph::Engine::Tripwire::Unwrap(reinterpret_cast<IUnknown*>(entry->shader)))) {
						DumpShader(shader, entry, std::span(*bytecode));
					} else {
						logger::warn("No captured bytecode for pixel shader {} descriptor {:X}", shader->fxpFilename ? shader->fxpFilename : "Unknown", entry->id);
					}
				}
				auto vertexShaderDesriptor = entry->id;
				auto pixelShaderDescriptor = entry->id;
				NormalizeLegacyUtilityDescriptors(*shader, vertexShaderDesriptor, pixelShaderDescriptor);
				state->ModifyShaderLookup(*shader, vertexShaderDesriptor, pixelShaderDescriptor);
				shaderCache->GetPixelShader(*shader, pixelShaderDescriptor, true);
				state->ModifyShaderLookup(*shader, vertexShaderDesriptor, pixelShaderDescriptor, true);
				shaderCache->GetPixelShader(*shader, pixelShaderDescriptor, true);
			}

			if (shaderCache->IsDiskCache() && shader->shaderType.get() == RE::BSShader::Type::Effect) {
				constexpr auto sharedRuntimeUnionDescriptor =
					static_cast<std::uint32_t>(SIE::ShaderCache::EffectShaderFlags::MultBlend) |
					static_cast<std::uint32_t>(SIE::ShaderCache::EffectShaderFlags::MotionVectorsNormals);
				shaderCache->GetPixelShader(*shader, sharedRuntimeUnionDescriptor, true);
				shaderCache->GetPixelShader(*shader,
					sharedRuntimeUnionDescriptor |
						static_cast<std::uint32_t>(SIE::ShaderCache::EffectShaderFlags::Deferred),
					true);
			}
		}
		BSShaderHooks::hk_LoadShaders(shader, stream);
	};
	static inline REL::Relocation<decltype(thunk)> func;
};

bool Hooks::BSShader_BeginTechnique::thunk(RE::BSShader* shader, uint32_t vertexDescriptor, uint32_t pixelDescriptor, bool skipPixelShader)
{
	auto state = globals::state;
	auto shaderCache = globals::shaderCache;

	const auto type = shader->shaderType.get();
	if (type == RE::BSShader::Type::Lighting) {
		constexpr auto pbrMato = static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::PbrMato);
		constexpr auto landscapeSeams = static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::LandscapeSeams);
		if (pixelDescriptor & pbrMato) {
			vertexDescriptor &= ~static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::Deferred);
			// Cached hybrid shaders can outlive the replacement toggle. Vanilla needs the base descriptor.
			if (!shaderCache->IsEnabled() || !state->ShaderEnabled(type))
				pixelDescriptor &= ~pbrMato;
		}

		// Vanilla has no shader for either flag. Drop them if the terrain or hybrid shader is unavailable.
		constexpr auto optionalLightingFlags = landscapeSeams | pbrMato;
		if (pixelDescriptor & optionalLightingFlags) {
			auto probeVertexDescriptor = vertexDescriptor;
			auto probePixelDescriptor = pixelDescriptor;
			state->ModifyShaderLookup(*shader, probeVertexDescriptor, probePixelDescriptor);
			if (shaderCache->GetVertexShader(*shader, probeVertexDescriptor) == nullptr ||
				shaderCache->GetPixelShader(*shader, probePixelDescriptor) == nullptr) {
				vertexDescriptor &= ~landscapeSeams;
				pixelDescriptor &= ~optionalLightingFlags;
			}
		}
	}

	state->updateShader = true;
	state->currentShader = shader;

	state->currentVertexDescriptor = vertexDescriptor;
	state->currentPixelDescriptor = pixelDescriptor;

	state->permutationData.VertexShaderDescriptor = vertexDescriptor;
	state->permutationData.PixelShaderDescriptor = pixelDescriptor;

	state->modifiedVertexDescriptor = vertexDescriptor;
	state->modifiedPixelDescriptor = pixelDescriptor;

	NormalizeLegacyUtilityDescriptors(*shader, state->modifiedVertexDescriptor, state->modifiedPixelDescriptor);
	state->ModifyShaderLookup(*shader, state->modifiedVertexDescriptor, state->modifiedPixelDescriptor);

	// Only check against non-shader bits
	state->permutationData.PixelShaderDescriptor = Util::ShaderDescriptor::UploadedPixelDescriptor(state->permutationData.PixelShaderDescriptor, state->modifiedPixelDescriptor, State::GetRuntimePixelBits(*shader));

	state->customVertexShader = nullptr;
	state->customPixelShader = nullptr;
	bool shaderFound = func(shader, vertexDescriptor, pixelDescriptor, skipPixelShader);

	if (!shaderFound && shaderCache->IsEnabled() && type > 0 && type < RE::BSShader::Type::Total &&
		state->enabledClasses[type - 1] && type != RE::BSShader::Type::Effect) {
		RE::BSGraphics::VertexShader* vertexShader = shaderCache->GetVertexShader(*shader, state->modifiedVertexDescriptor);
		RE::BSGraphics::PixelShader* pixelShader = shaderCache->GetPixelShader(*shader, state->modifiedPixelDescriptor);
		if (vertexShader == nullptr || (!skipPixelShader && pixelShader == nullptr)) {
			shaderFound = false;
		} else {
			state->settingCustomShader = true;
			// Through the engine's context, which keeps the bind in graph mode.
			RenderGraph::Engine::Flush::BindVertexShader(reinterpret_cast<ID3D11VertexShader*>(vertexShader->shader));
			state->customVertexShader = vertexShader;
			*globals::game::currentVertexShader = vertexShader;
			CS_ENGINE_READ(Shaders, CapturePoint, globals::game::stateUpdateFlags)->set(RE::BSGraphics::DIRTY_VERTEX_DESC);
			if (skipPixelShader) {
				pixelShader = nullptr;
			}
			*globals::game::currentPixelShader = pixelShader;
			state->customPixelShader = pixelShader;
			if (pixelShader)
				RenderGraph::Engine::Flush::BindPixelShader(reinterpret_cast<ID3D11PixelShader*>(pixelShader->shader));
			state->settingCustomShader = false;
			shaderFound = true;
		}
	}

	state->lastModifiedVertexDescriptor = state->modifiedVertexDescriptor;
	state->lastModifiedPixelDescriptor = state->modifiedPixelDescriptor;

	return shaderFound;
}

namespace LightingExtensions
{
	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			globals::state->UpdateLightingShaderPermutation(pass);
			func(shader, pass, renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace EffectExtensions
{
	struct BSEffectShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			func(shader, pass, renderFlags);
			ExternalEmittance::UpdatePermutation(pass);
			globals::state->UpdateEffectShaderPermutation(pass);
			globals::state->permutationData.EffectRadius = pass->geometry->worldBound.radius;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace SkyExtensions
{
	struct BSSkyShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			globals::state->UpdateSkyShaderPermutation(pass);
			VanillaBinding::BindSkyResources(pass);
			if (globals::features::effects11.loaded)
				globals::features::effects11.ModifySky(pass);
			func(shader, pass, renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace GrassExtensions
{
	struct BSGrassShaderProperty_ctor
	{
		static RE::BSLightingShaderProperty* thunk(RE::BSLightingShaderProperty* property)
		{
			NativeHooks::Fired<BSGrassShaderProperty_ctor>();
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

	struct BSGrassShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			// Grass Optimizations' setup replaces this for its buckets, and covered shapes draw nothing.
			if (globals::features::grassOptimizations.SetupGrassPass(shader, pass) != GrassOptimizations::GrassPassSetup::kNative)
				return;

			func(shader, pass, renderFlags);
			LegacyGraphicsCompatibility::BindLegacyGrassPerGeometryToPixelShader();

			auto state = globals::state;

			// A grass pixel shader from a pre-1.7.99 Shaders.bsa lacks the full PerGeometry group, so bind the vertex shader's group instead.
			if (state->customPixelShader && !LegacyGraphicsCompatibility::IsLegacyVersion()) {
				const auto level = RE::BSGraphics::ConstantGroupLevel::PerGeometry;
				REX::W32::D3D11_BUFFER_DESC desc{};

				if (auto* pixelBuffer = globals::game::shadowState->GetPSConstantGroup(level).buffer)
					pixelBuffer->GetDesc(&desc);

				if (desc.byteWidth < 0x160) {
					auto* buffer = reinterpret_cast<ID3D11Buffer*>(globals::game::shadowState->GetVSConstantGroup(level).buffer);
					globals::d3d::context->PSSetConstantBuffers(static_cast<UINT>(level), 1, &buffer);
				}
			}

			const auto* shaderProperty = static_cast<RE::BSShaderProperty*>(pass->geometry->GetGeometryRuntimeData().shaderProperty.get());
			// TruePBR marks converted grass properties with kMenuScreen.
			state->SetGrassFlags(shaderProperty && shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting),
				shaderProperty && shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen));

			const auto& bound = pass->geometry->GetModelData().modelBound;
			state->permutationData.GrassCanopyHeight = GrassLighting::GetCanopyHeight(bound.center.z, bound.radius);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace WaterBlendHistory
{
	struct BSImagespaceShader_Render
	{
		static void thunk(void* imageSpaceShader, RE::BSTriShape* shape, RE::ImageSpaceEffectParam* param)
		{
			auto& renderTargets = CS_ENGINE_READ(ShadowState, CapturePoint, globals::game::shadowState)->GetRuntimeData().renderTargets;

			// Clear stale coverage left by discarded non-water pixels
			const float clearColor[4] = { 0.f, 0.f, 0.f, 0.f };
			const auto target = renderTargets[1];
			// Engine target fields can be tripwire handles: DXVK's context takes the wrapped view.
			globals::d3d::context->ClearRenderTargetView(
				RenderGraph::Engine::Tripwire::Unwrap(CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)->GetRuntimeData().renderTargets[target].RTV),
				clearColor);

			func(imageSpaceShader, shape, param);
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
			NativeHooks::Fired<Precipitation_Restore>();
			const auto previous = *geometry;
			func(geometry, data, cubeSize, density);
			if (previous != *geometry) {
				auto* sky = CS_ENGINE_READ(Sky, CapturePoint, RE::Sky::GetSingleton());
				DetachRetiredPrecipitation(previous, sky ? sky->precip : nullptr);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Sky_UpdateColors
	{
		static void thunk(RE::Sky* sky, float a_delta)
		{
			NativeHooks::Fired<Sky_UpdateColors>();
			func(sky, a_delta);
			// Moonlight colours feed Effects11's grading; the dim must follow it, as its colour filter lifts zero
			globals::features::skySync.ApplyMoonlightColors(sky);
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
			NativeHooks::Fired<Sky_UpdateWeather>();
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
			NativeHooks::Fired<Sky_SetDirectionalAmbientColors>();
			if (globals::features::effects11.loaded) {
				const Effects11::GameSideFactors factors;
				globals::features::effects11.CheckCommonData();
				if (globals::features::effects11.enableEffect) {
					// The engine passes Sky's own cube by reference, so overriding in place would
					// compound on every call Sky has not recomputed colors for.
					Effects11::DirectionalAmbientColors overridden = DirectionalAmbientColors;
					globals::features::effects11.OverrideAmbientLighting(overridden);
					if (auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky); sky && &DirectionalAmbientColors.directionalAmbientColors[0][0] == &sky->directionalAmbientColors[0][0])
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

namespace PostProcessingExtensions
{
	struct Main_HDRTonemapBlendCinematic_Render
	{
		static void thunk(RE::ImageSpaceManager* a1, RE::ImageSpaceEffect* a2, uint32_t a3, uint32_t a4, RE::ImageSpaceShaderParam* a5)
		{
			RenderGraph::Engine::TonemapCallSite(a3, a4, [&](uint32_t a_source) { func(a1, a2, a_source, a4, a5); });
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSParticleShader_SetupGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
		{
			// Snow and rain follow the shared wind (Wind page): they surge along it with the gust (Precipitation Gust) and turn
			// with the storm wind shifts. Precipitation is drawn from a wrapping cube whose scroll offset the engine integrates
			// on the CPU from its own wind before this call, so the difference (our wind minus the engine's, plus the gust push)
			// is integrated here and added on top, with its per-frame step on the frame velocity (the rain streak direction).
			// Both are put back after the draw.
			RE::BSParticleShaderCubeEmitter* cube = nullptr;
			RE::NiPoint3 savedComposite{}, savedFrameVelocity{};
			auto& wind = globals::features::wind;
			if (wind.DriftsPrecipitation() && Pass && Pass->shaderProperty) {
				if (const auto* property = netimmerse_cast<RE::BSParticleShaderProperty*>(Pass->shaderProperty)) {
					auto* candidate = property->particleEmitter;
					// Only the engine's snow and rain emitter classes (both derive from BSParticleShaderCubeEmitter, whose layout the
					// fields below are read from), each with its own type tag.
					static const std::uintptr_t snowVtable = RE::VTABLE_BSParticleShaderSnowEmitter[0].address();
					static const std::uintptr_t rainVtable = RE::VTABLE_BSParticleShaderRainEmitter[0].address();
					const auto vtable = candidate ? *reinterpret_cast<const std::uintptr_t*>(candidate) : 0;
					if (candidate && ((vtable == snowVtable && candidate->emitterType == RE::BSParticleShaderEmitter::EMITTER_TYPE::kSnow) ||
										 (vtable == rainVtable && candidate->emitterType == RE::BSParticleShaderEmitter::EMITTER_TYPE::kRain))) {
						cube = static_cast<RE::BSParticleShaderCubeEmitter*>(candidate);
						savedComposite = cube->compositeOffsetVector;
						savedFrameVelocity = cube->frameVelocityVector;
						wind.DriftPrecipitation(candidate->emitterType == RE::BSParticleShaderEmitter::EMITTER_TYPE::kRain, cube->windVelocity, cube->cubeSize,
							cube->compositeOffsetVector, cube->frameVelocityVector);
					}
				}
			}
			func(This, Pass, RenderFlags);
			if (cube) {
				cube->compositeOffsetVector = savedComposite;
				cube->frameVelocityVector = savedFrameVelocity;
			}
			if (globals::features::realRain.loaded && !RenderGraph::Engine::GraphMode())
				globals::features::realRain.ModifyParticle(Pass);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSParticleShader_RestoreGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
		{
			// Before the engine restores its state, while the rain draw's targets and occlusion map are still bound
			if (globals::features::realRain.loaded && !RenderGraph::Engine::GraphMode()) {
				globals::features::realRain.DrawDropCopies();
				globals::features::realRain.DrawRainLayers();
				globals::features::realRain.RestoreParticleResources();
			}
			func(This, Pass, RenderFlags);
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
		PluginPresents::NoteEntry(SyncInterval, Flags, _ReturnAddress());
		const HRESULT retval = RenderFrameEnd(This, SyncInterval, Flags);
		PluginPresents::NoteResult(retval);
		RenderGraph::Engine::Native::RenderThread::NotePresented();
		// The game side of the Present point: the test runner's milestones and steps read and queue game work. A routed update runs it at
		// its publish, so a routed render's Present has none.
		if (!RenderGraph::Engine::Native::RenderThread::InRoutedRender())
			Testing::OnGamePresent();
		return retval;
	}

	/**
	* @brief The render side's frame end: the UI stage, DCLF's frame end, the present, the seal, pacing, metrics, the features' Reset,
	* the test runner's shots and exit. It reads only the adopted snapshot, CS's frame and render-owned state (the live-read
	* detector's Half::FrameEnd scope), so the render thread can call it. Today on the thread that presents.
	*/
	static HRESULT RenderFrameEnd(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
	{
		// The engine lock's 1/61 s, held here from one Present to the next while bLockFramerate is CS's to hold (no Reflex), so the
		// work below counts toward the interval. The engine's own wait ended where this one sits.
		if (const auto waited = ExternalLimits::WaitAtPresent(); waited.count() > 0)
			FrameTiming::AddWaitMs(std::chrono::duration<double, std::milli>(waited).count());
		RenderGraph::Engine::Native::RenderThread::NotePresentEntered();
		// Nsight Perf passes span one frame's rendering: ended before the overlay and Present, begun after.
		GpuCounters::OnPresentBegin();
		// A feature or the engine writing a target field is fatal in graph modes.
		RenderGraph::Engine::Targets::CheckFields("at the present");

		ZoneScopedN("CS.Present");
		const Snapshot::EngineReads::RenderHalfScope half(Snapshot::EngineReads::Half::FrameEnd);
		{
			// Instrumentation: the render thread's CPU time over the last Present-to-Present period (its thread cycles at the TSC's
			// rate against the wall clock), plotted for Tracy. Less than the period means the thread slept or waited in it.
			static ULONG64 lastCycles = 0;
			static std::uint64_t lastTsc = 0;
			static LARGE_INTEGER lastQpc{};
			ULONG64 cycles = 0;
			QueryThreadCycleTime(GetCurrentThread(), &cycles);
			const std::uint64_t tsc = __rdtsc();
			LARGE_INTEGER qpc, freq;
			QueryPerformanceCounter(&qpc);
			QueryPerformanceFrequency(&freq);
			if (lastTsc && tsc > lastTsc) {
				[[maybe_unused]] const double wallMs = static_cast<double>(qpc.QuadPart - lastQpc.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
				TracyPlot("CS.RenderThread.CpuMs", wallMs * static_cast<double>(cycles - lastCycles) / static_cast<double>(tsc - lastTsc));
			}
			lastCycles = cycles;
			lastTsc = tsc;
			lastQpc = qpc;
		}
		{
			ZoneScopedN("CS.Present.Begin");
			GpuTimingSource::OnPresent();
			HangWatchdog::OnPresent();
			GpuEventTimers::OnPresent();
		}

		// DLSS-G on Vulkan requires SyncInterval 0.
		{
			auto& up = globals::features::upscaling;
			if (up.loaded) {
				const bool dlssgActive = up.IsFrameGenerationActive() &&
				                         up.GetFrameGenMethod() == Upscaling::FrameGenMethod::kDLSSG;
				// Force the unsynced present only when DLSS-G says vsync is unusable (SL-VSYNC-011),
				// not for every DLSS-G frame.
				const bool dlssgNoVsync = dlssgActive && !Streamline::GetSingleton()->IsDLSSGVsyncSupported();
				SyncInterval = dlssgNoVsync ? 0u : (up.settings.vsync ? 1u : 0u);
				if (dlssgActive) {
					auto* sl = Streamline::GetSingleton();
					sl->QueryDLSSGCapabilities();
				}
			}
		}

		auto* streamline = Streamline::GetSingleton();
		streamline->SetPCLMarker(Streamline::PclMarker::RenderSubmitEnd);
		streamline->SetPCLMarker(Streamline::PclMarker::TriggerFlash);
		if (!Streamline::PresentMarkersOnSubmit())
			streamline->SetPCLMarker(Streamline::PclMarker::PresentStart);

		FrameAnchors::Run(FrameAnchors::Anchor::Present);

		// The frame's end in the stream, once a frame, after the UI stage's commit (in the present below; after the chain when it did not
		// present): what DCLF puts in DXVK's stream for the frame (its CPU frame signal), before the present sends the stream on (its
		// features' Reset, EndFrame, runs after the present); then the render thread's pacing point (RenderGraphRuntime::SignalFramePace),
		// unless frame generation paces the present itself. After the commit, they follow the UI stage's block in stream order, and their
		// D3D11 work (a flush, release queries) is outside the stage's window.
		// The presenter knows whether a presentation layer paces the presents.
		auto& presenter = FrameGen::ActivePresenter();
		const bool pacedByCS = !presenter.LayerPaces();
		bool frameEndQueued = false;
		const auto queueFrameEnd = [&] {
			if (std::exchange(frameEndQueued, true))
				return;
			if (globals::features::drawcallLimitFix.loaded)
				globals::features::drawcallLimitFix.BeforePresent();
			RenderGraphRuntime::Get().SignalFramePace(pacedByCS);
		};

		using PresentFn = std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>;
		// The frame's end, then a_present. HDR Display's deferred composite runs it at its own present, after HDR output.
		const auto frameEnd = [&](IDXGISwapChain* sc, UINT si, UINT f, const PresentFn& a_present) -> HRESULT {
			ZoneScopedN("CS.Present.NativeWait");
			// The UI stage's commit point: just before the present. The capture point comes first in native mode with the UI stage, so
			// a screenshot is a pass of the stage (its Capture step, after the overlay).
			if (FrameAnchors::HeldByStage(FrameAnchors::Anchor::Capture))
				globals::features::screenshotFeature.ProcessCaptureRequest();
			(void)FrameAnchors::TapPoint(RenderGraph::Frame::SegmentId::Ui);
			// The UI stage commits before the present (BeforeGpuWork).
			FrameAnchors::BeforeGpuWork("the present");
			queueFrameEnd();
			// The frame's epochs still on the submission thread reach the queue before the present. A loading screen's thread
			// presenting without owning rendering drains too: it copies what the owner's epochs draw.
			// Native mode: the render owner's present is an entry on the submission thread's queue,
			// after the frame's epochs, so it does not drain (Native's QueuePresent). Guest mode: the epochs are in DXVK's stream
			// already, and DXVK's CS thread waits there for the submission thread, so the render owner does not drain either.
			const bool holdsPresent = globals::features::drawcallLimitFix.loaded && globals::features::drawcallLimitFix.LoadHoldsPresents() &&
			                          !globals::features::upscaling.IsFrameGenerationActive();
			// Native keeps the queued present with frame generation on: the swap chain's layer presents on the submission thread.
			const bool queuedPresent = !holdsPresent && RenderGraphRuntime::Get().QueuesPresent();
			if (!queuedPresent)
				RenderGraphRuntime::Get().DrainSubmissions("the present", true);
			GpuEventTimers::BeginEvent("mark before native present");
			GpuEventTimers::EndEvent();
			// A load without a loading menu (or a re-entry), held until Drawcall Limit Fix draws its objects: the previous frame
			// stays on screen. The frame's work is sent on as a present would send it. Not with frame generation, which presents
			// itself.
			if (holdsPresent) {
				presenter.HoldPresent();
				// Other plugins go on drawing into their own textures.
				RenderGraph::Engine::Tripwire::ForeignDraws::RunHeldPresent();
				// Driver memory waits for a present to be freed, and frames go on without one.
				RenderGraph::Engine::Native::FreeSlice::AfterPresent(!RenderGraph::Engine::Native::RenderThread::InRoutedRender());
				return S_OK;
			}
			// kFRAMEBUFFER is a CS slot: guest copies its current version into DXVK's back buffer (lane P), native's present copies it.
			presenter.CopyFrame(sc);
			// Other plugins' overlays (ImGui menus drawn on the engine's context). Guest mode composites them over the copied frame.
			// Native mode composes them into a texture that CS's ImGui frame draws from the next frame on.
			if (RenderGraph::Mode::Guest())
				RenderGraph::Engine::Tripwire::ForeignDraws::Composite(sc);
			else if (RenderGraph::Engine::Native::Active())
				RenderGraph::Engine::Tripwire::ForeignDraws::ComposeNative();
			RenderGraph::Engine::Tripwire::ForeignDraws::ServePresentedShot(sc);
			// Native mode's present is queued: the submission thread stamps it (FrameTiming). Elsewhere the call is the present, and
			// its time blocked is the wait for the GPU or the display.
			const bool stampsHere = !RenderGraph::Engine::Native::Active();
			// The present blocks for the GPU or the display: the engine's jobs waiting for this update's draw run meanwhile.
			if (stampsHere) {
				Snapshot::SealBeforePresent();
				Simulation::Lane::BeforePresent();
			}
			GpuFrameTimer::EndFrame();
			const auto presentCall = std::chrono::steady_clock::now();
			const auto presented = a_present(sc, si, f);
			if (stampsHere) {
				FrameTiming::OnPresented();
				FrameTiming::AddWaitMs(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - presentCall).count());
			}
			// Native: queued driver frees. A present the render thread did not make (a menu's, a loading screen's) frees some here.
			RenderGraph::Engine::Native::FreeSlice::AfterPresent(!RenderGraph::Engine::Native::RenderThread::InRoutedRender());
			GpuEventTimers::BeginEvent("mark after native present");
			GpuEventTimers::EndEvent();
			return presented;
		};

		HRESULT retval;
		{
		ZoneScopedN("CS.Present.Chain");
		retval = globals::features::hdrDisplay.HandleSwapChainPresent(
			This,
			SyncInterval,
			Flags,
			[&](IDXGISwapChain* swapChain, UINT syncInterval, UINT presentFlags) {
				return globals::features::upscaling.PresentWithFrameGeneration(
					swapChain, syncInterval, presentFlags,
					[&](IDXGISwapChain* sc, UINT si, UINT f) {
						// HDR Display's deferred composite ends the frame at its own present.
						if (globals::features::hdrDisplay.IsPresentSuppressed())
							return func(sc, si, f);
						return frameEnd(sc, si, f, [](IDXGISwapChain* a_sc, UINT a_si, UINT a_f) { return func(a_sc, a_si, a_f); });
					});
			},
			frameEnd);
		}

		// A chain that returned without presenting (occluded, a failed frame generation present).
		queueFrameEnd();
		GpuFrameTimer::BeginFrame();
		if (!Streamline::PresentMarkersOnSubmit())
			streamline->SetPCLMarker(Streamline::PclMarker::PresentEnd);

		const bool presentSucceeded = SUCCEEDED(retval);
		// A removed device (DXVK's or native D3D11's Present): the test run ends with device-lost.
		if (retval == DXGI_ERROR_DEVICE_REMOVED || retval == DXGI_ERROR_DEVICE_RESET || retval == DXGI_ERROR_DEVICE_HUNG) {
			const auto reason = globals::d3d::device ? static_cast<std::uint32_t>(globals::d3d::device->GetDeviceRemovedReason()) : 0u;
			Testing::ReportDeviceLost(fmt::format("Present returned 0x{:08X}, removed reason 0x{:08X}", static_cast<std::uint32_t>(retval), reason), 0, {}, {});
		}
		{
			ZoneScopedN("CS.Present.SurfaceState");
			presenter.AfterPresent(presentSucceeded);
			streamline->CaptureDLSSGPresentState();
		}

		// What the graph submitted before the present is on its way to the device: the points a mid-frame producer may wait for.
		if (presentSucceeded)
			RenderGraphRuntime::Get().SealPresented();
		// CS_ORG_ENGINE_CONSTANTS=1: every anchor of the frame has run, so the frame's captured constants can retire.
		RenderGraph::Engine::Constants::EndFrame();
		// Graph modes: the dynamic ring's full chunks of the ended frame go back, outside every stage's window, and the buffer census logs.
		RenderGraph::Engine::Buffers::EndFrame();
		{
			ZoneScopedN("CS.Present.FramePace");
			const auto paceStart = std::chrono::steady_clock::now();
			RenderGraphRuntime::Get().WaitFramePace();
			FrameTiming::AddWaitMs(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - paceStart).count());
		}

		// Collect the overlay's frame metrics here rather than from its draw path, so hiding the
		// overlay does not stop measurement and then feed the whole hidden interval back as a
		// single frame. Cheap, and self-limiting to once per game frame.
		{
			ZoneScopedN("CS.Present.Metrics");
			globals::features::performanceOverlay.UpdateMetrics();
		}

		// Ground-truth present rate. The overlay's numbers only exist while it is being drawn, so
		// when the question is "why does the frame rate never exceed the refresh rate" there was
		// nothing measured anywhere. This counts real presents through the hook, which is the
		// rendered rate; multiply by the frame-generation multiplier for the displayed rate.
		if (presentSucceeded) {
			using clock = std::chrono::steady_clock;
			static clock::time_point s_rateStart = clock::now();
			static uint32_t s_rateFrames = 0u;
			static std::uint64_t s_rateSnapshot = Snapshot::CurrentId();
			++s_rateFrames;
			const auto now = clock::now();
			const double elapsed = std::chrono::duration<double>(now - s_rateStart).count();
			if (elapsed >= 5.0) {
				auto& up = globals::features::upscaling;
				const uint32_t mult = streamline->GetFrameGenerationMultiplier();
				const double rendered = double(s_rateFrames) / elapsed;
				// Game updates: snapshot ids are one per update, so the id's advance counts the dropped ones too.
				const std::uint64_t snapshot = Snapshot::CurrentId();
				const double updates = double(snapshot - std::exchange(s_rateSnapshot, snapshot)) / elapsed;
				// Report the generation multiplier, do not multiply by it. DLSSGState's
				// numFramesActuallyPresented is a per-query count that alternates 1/2, so folding it
				// into a "displayed" figure produced readings that looked like frame generation had
				// stopped when it had not.
				logger::info("[Perf] rendered {:.1f} fps | game {:.1f} updates/s | lastGenMultiplier={} | fg={} method={} syncInterval={}",
					rendered, updates, mult,
					up.IsFrameGenerationActive() ? "on" : "off",
					up.GetFrameGenMethod() == Upscaling::FrameGenMethod::kDLSSG ? "DLSS-G" : "FSR-FG",
					SyncInterval);
				s_rateStart = now;
				s_rateFrames = 0u;
			}
		}

		// After Present (upstream #2354): frameCount and every feature's Reset (DCLF's EndFrame among them) belong to the frame just presented.
		{
			ZoneScopedN("CS.Present.Reset");
			FrameTiming::RegisterThread(FrameTiming::Thread::Render);
			GpuEventTimers::PassSkipAfterPresent();
			globals::state->Reset();
		}
		// The test runner's render side: the render frame count, the live-image shots, the exit. Not a feature's: it runs with every
		// feature off.
		Testing::OnFrameEnd();
		StallProbe::OnPresent();

		FrameRecorder::OnPresentEnd();

		GpuCounters::OnPresentEnd();

		TracyD3D11Collect(globals::state->tracyCtx);

		return retval;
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
	auto* renderer = CS_ENGINE_READ(Renderer, CapturePoint, RE::BSGraphics::Renderer::GetSingleton());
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
	logger::warn("[Display] Adapter {} ({}) reports no monitor (0x{:08X}): starting borderless instead of fullscreen, which would crash. "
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

/** @brief Logs the GPUs in the order the game numbers them, so a log shows which one its adapter setting names. */
static void LogAdapters(IDXGIFactory* a_factory)
{
	winrt::com_ptr<IDXGIAdapter> adapter;
	for (UINT i = 0; SUCCEEDED(a_factory->EnumAdapters(i, adapter.put())) && adapter; ++i) {
		DXGI_ADAPTER_DESC desc{};
		adapter->GetDesc(&desc);
		logger::info("[Display] GPU {}: {} ({} MB)", i, Util::WStringToString(desc.Description), desc.DedicatedVideoMemory >> 20);
		adapter = nullptr;
	}
}

/**
 * @brief CS_TEST_ADAPTER=<part of its name>: the game makes its device on that GPU. A PC with two can then test both: the game
 * itself takes the first one whatever its INI says.
 */
static void TakeTestAdapter(IDXGIFactory* a_factory)
{
	const auto wanted = Switches::Value("CS_TEST_ADAPTER");
	auto* renderer = wanted.empty() ? nullptr : CS_ENGINE_READ(Renderer, CapturePoint, RE::BSGraphics::Renderer::GetSingleton());
	if (!renderer)
		return;
	winrt::com_ptr<IDXGIAdapter> adapter;
	for (UINT i = 0; SUCCEEDED(a_factory->EnumAdapters(i, adapter.put())) && adapter; ++i) {
		DXGI_ADAPTER_DESC desc{};
		adapter->GetDesc(&desc);
		adapter = nullptr;
		if (!Util::WStringToString(desc.Description).contains(wanted))
			continue;
		renderer->GetRuntimeData().uiAdapter = i;
		logger::info("[Display] CS_TEST_ADAPTER: the game gets GPU {}", i);
		return;
	}
	logger::error("[Display] CS_TEST_ADAPTER: no GPU's name contains '{}'", wanted);
}

/** @brief The game's only call is in its device creation, which reads the adapter and the fullscreen setting after it. */
HRESULT WINAPI hk_CreateDXGIFactory(REFIID, void** ppFactory)
{
	const HRESULT hr = ptrCreateDXGIFactory(__uuidof(IDXGIFactory4), ppFactory);
	if (SUCCEEDED(hr) && ppFactory && *ppFactory) {
		auto* factory = static_cast<IDXGIFactory4*>(*ppFactory);
		LogAdapters(factory);
		TakeTestAdapter(factory);
		LeaveFullscreenWithoutOutput(factory);
	}
	return hr;
}

void Hooks::RequireDevice(HRESULT a_result, const wchar_t* a_adapter)
{
	if (SUCCEEDED(a_result))
		return;
	RenderGraph::Fatal("the game's device creation",
		fmt::format("D3D11CreateDeviceAndSwapChain failed on {} (0x{:08X})", Util::WStringToString(a_adapter), static_cast<std::uint32_t>(a_result)),
		{ .what = I18n::GetSingleton()->Format("ui.fatal.device", { { "gpu", Util::WStringToString(a_adapter) } }, "Skyrim could not start drawing on this graphics card: {gpu}"),
			.advice = T("ui.fatal.device_advice", "Update the graphics driver. If the PC has more than one graphics card, try turning the others off in Device Manager.") });
}

decltype(&D3D11CreateDeviceAndSwapChain) ptrD3D11CreateDeviceAndSwapChain;

HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(
	IDXGIAdapter* pAdapter,
	D3D_DRIVER_TYPE DriverType,
	HMODULE Software,
	UINT Flags,
	[[maybe_unused]] const D3D_FEATURE_LEVEL* pFeatureLevels,
	[[maybe_unused]] UINT FeatureLevels,
	UINT SDKVersion,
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
	logger::info("D3D11CreateDeviceAndSwapChain intercepted (forcing D3D_FEATURE_LEVEL_11_1)");

	const D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_1;

	DXGI_SWAP_CHAIN_DESC modifiedDesc = *pSwapChainDesc;

	if (globals::features::hdrDisplay.loaded) {
		modifiedDesc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
		modifiedDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		if (modifiedDesc.BufferCount < 2)
			modifiedDesc.BufferCount = 2;

		HDRDisplay::wasExclusiveFullscreen = !modifiedDesc.Windowed;

		logger::info("[HDR] Upgraded swap chain: R10G10B10A2_UNORM + FLIP_DISCARD");
	}

	// CS_ORG_NATIVE=1: no D3D11 device. BasicRHI's device and ORG's swap chain, with tripwire handles for the engine.
	if (RenderGraph::Engine::Native::Requested())
		return RenderGraph::Engine::Native::CreateDeviceAndSwapChain(pAdapter, &modifiedDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);

	auto ret = ptrD3D11CreateDeviceAndSwapChain(pAdapter,
		DriverType,
		Software,
		Flags,
		&featureLevel,
		1,
		SDKVersion,
		&modifiedDesc,
		ppSwapChain,
		ppDevice,
		pFeatureLevel,
		ppImmediateContext);
	Hooks::RequireDevice(ret, adapterDesc.Description);

	return ret;
}

void Hooks::BSGraphics_SetDirtyStates::thunk(bool isCompute)
{
	func(isCompute);
	globals::state->Draw(isCompute);
	if (!isCompute)
		VanillaBinding::BindDrawResources();
}

void Hooks::BSBatchRenderer_RenderPassImmediately1::thunk(RE::BSRenderPass* pass, uint32_t technique, bool alphaTest, uint32_t renderFlags)
{
	// Software-pipeline the batch walk: BSBatchRenderer iterates pass->passGroupNext chains
	// whose nodes live scattered across the engine's contiguous 4.7 MB render-pass arena
	// (65535 x 72 B slots; the pool's lock-free LIFO freelist scrambles with alloc/free
	// churn), so nearly every iteration begins with a cold-line load of the next node.
	// Live IP-sampling of the render thread showed these loads as its single hottest
	// cluster (RenderPassImmediately+0x1f/+0x64/+0x8d). Prefetching the next pass one
	// iteration ahead lets its lines arrive while the current pass renders. A pass is
	// 72 bytes at a 72-byte stride, so a node can straddle two cache lines.
	if (auto* next = pass->passGroupNext) {
		_mm_prefetch(reinterpret_cast<const char*>(next), _MM_HINT_T0);
		_mm_prefetch(reinterpret_cast<const char*>(next) + 64, _MM_HINT_T0);
	}
	func(pass, technique, alphaTest, renderFlags);
}

struct ID3D11Device_CreateVertexShader
{
	static HRESULT thunk(ID3D11Device* This, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader)
	{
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
		NativeHooks::Fired<BSShaderRenderTargets_Create>();
		// DeclareSet checking native resize sizes: the engine's set alone, recording sizes only.
		if (RenderGraph::Engine::Targets::Probing())
			return func();
		static int calls = 0;
		// Graph modes: after the first set CS owns the targets. A later set only records shapes, and the set's declarations follow.
		const bool laterSet = RenderGraph::Engine::Targets::OwnsSets();
		if (++calls > 1 && !laterSet)
			logger::warn("[Hooks] the engine is creating its render targets again (call {}); CS's resources are not made for that", calls);
		if (globals::features::hdrDisplay.loaded)
			globals::features::hdrDisplay.PreCreateRenderTargets();
		{
			// Everything the game creates here is its render targets (VRAM attribution); each is then labeled by name.
			Vram::OwnerScope vramScope("Game/RenderTarget");
			RenderGraph::Engine::Targets::BeginSet();
			func();
			RenderGraph::Engine::Targets::EndSet();
		}
		// State::Setup and ReInit run once a session in graph modes. Features follow their declarations.
		if (laterSet)
			return;
		globals::ReInit();
		Vram::TagGameRenderTargets(true);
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

/**
 * @brief The engine's buffered DirectInput read (SE 67376, AE 68678): Acquire, Poll, then GetDeviceData into the device's record
 * buffer, with the record count in and out. When GetDeviceData fails, DirectInput leaves the count as it came in: a device that
 * lost its acquisition after Acquire returned (the window losing the foreground between the two, DIERR_NOTACQUIRED or
 * DIERR_INPUTLOST) hands back the full buffer size. The device polls (the keyboard's is AE 68782) then read that many records from
 * a buffer holding old or never-written bytes, and index their key arrays with the garbage scan codes. A failed read reads nothing.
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
			const bool wantReflex = upscaling.GetEffectiveReflex();
			// One limiter: the cap the engine's lock or SSE Display Tweaks would apply after the record is Reflex's too, in
			// rendered frames. DLSS-G's limit is on the presented cadence (GetRenderedFrameRateLimit), so it is multiplied there.
			double externalFpsLimit = ExternalLimits::RenderedFrameRateLimit();
			if (externalFpsLimit > 0.0 && upscaling.IsFrameGenerationActive() && upscaling.GetFrameGenMethod() == Upscaling::FrameGenMethod::kDLSSG)
				externalFpsLimit *= static_cast<double>(std::max(1u, Streamline::GetSingleton()->GetFrameGenerationMultiplier()));
			const double renderedFpsLimit = ExternalLimits::Tighter(upscaling.GetRenderedFrameRateLimit(), externalFpsLimit);
			// Hand the cap to Reflex even when Reflex's low-latency mode is off. The frame limiter is
			// independent of the mode -- sl_reflex.h: "This setting is independent of
			// ReflexOptions::mode; it can even be used with mode == ReflexMode::eOff" -- and the driver
			// paces it far better than DXVK's limiter can. DXVK applies its cap from
			// Presenter::signalFrame, i.e. on the submission thread after the present has already
			// gone out, whereas Reflex sleeps in the render loop before simulation. That difference is
			// visible as frame-time spikes on the FSR-FG path, which is the only path that was left on
			// DXVK's limiter, and which does not show them under DLSS-G's Reflex cap at the same rate.
			const uint32_t reflexLimitUs = renderedFpsLimit > 0.0 ?
				static_cast<uint32_t>(std::lround(1000000.0 / renderedFpsLimit)) : 0u;
			Streamline::GetSingleton()->UpdateReflex(wantReflex, wantReflex && upscaling.settings.reflexBoost, reflexLimitUs);
			// The present mode follows the frame-rate setting (tear-free only while a cap paces the
			// output), so it has to be re-evaluated when that setting changes at runtime.
			upscaling.UpdatePresentModePreference();
			// Reflex owns the cap outright. DXVK's limiter is gone -- it applied the cap from
			// Presenter::signalFrame, on the submission thread after the present had already gone
			// out, which is too late to pace anything, and having a second limiter that could
			// engage at all was a source of frame-time spikes rather than a safety net.
			Streamline::GetSingleton()->SetPCLMarker(Streamline::PclMarker::SimulationStart);
		}

		FrameTiming::RegisterThread(FrameTiming::Thread::Main);

		// The stall probe's latency chain: the devices were just read. A test's "look" mouse counts join the poll here.
		StallProbe::OnInputPoll();
		const auto look = Testing::TakeLookCounts();

		bool blockedDevice = true;

		auto menu = globals::menu;

		if (a_events) {
			if (auto* inputManager = RE::BSInputDeviceManager::GetSingleton()) {
				if (const auto* mouse = inputManager->GetMouse(); mouse && HasMouseWheelEvent(*a_events))
					menu->RecordDirectInputWheelDelta(mouse->GetRuntimeData().dInputNextState.z);
			}
			menu->ProcessInputEvents(a_events);

			if (*a_events) {
				if (auto device = (*a_events)->GetDevice()) {
					// Block all devices except gamepad when menu is open
					blockedDevice = (device != RE::INPUT_DEVICES::INPUT_DEVICE::kGamepad);
				}
			}
		}

		// The UI's game-side writes (vanity camera, keyboard reset after a focus change), here on the game thread.
		menu->UpdateGameSide();

		// The menu is open, eat all keypresses; during active flying preview, let input reach the game for movement/camera.
		// The UI state is what the last ImGui frame published, so the ImGui frame may run on another thread.
		if (blockedDevice && menu->SwallowsGameInput() && !menu->PreviewFliesPublished()) {
			constexpr RE::InputEvent* const dummy[] = { nullptr };
			func(a_dispatcher, dummy);
			CameraLatency::LateLook::OnPollLookOwner(true);
			return;
		}

		RE::InputEvent* stickHead = nullptr;
		a_events = Testing::WithStick(a_events, stickHead);
		func(a_dispatcher, a_events);
		CameraLatency::LateLook::OnPollLookOwner(false);
		CameraLatency::LateLook::OnPollDispatched(a_events);
		Testing::ApplyLook(look);
		Testing::DispatchHeldKeys(reinterpret_cast<Testing::InputDispatch>(func.address()), a_dispatcher);
		if (StallProbe::On())
			if (const auto* controls = RE::PlayerControls::GetSingleton())
				StallProbe::OnLookHop(StallProbe::LookHop::Poll, controls->data.lookInputVec.x);
		globals::features::screenshotFeature.SuppressVanillaMultiScreenshot();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

namespace Hooks
{
	/**
	 * @brief Device creation (SE 75589, AE 77396), detoured at its entry. Guest mode wraps the device and context as soon as they exist.
	 *
	 * ImGui plugins such as Open Animation Replacer hook the call to this function in Renderer::Init and read the device and
	 * context right after it. A detour at the entry runs inside their hook, so they get the handles and their draws reach the
	 * overlay. Wrapping later, at InitD3D, would leave them DXVK's own context, and their draws would land under the frame copy.
	 */
	struct BSGraphics_Renderer_CreateDeviceAndSwapChain
	{
		static void thunk()
		{
			func();
			RenderGraph::Engine::Tripwire::InstallGuestDevice();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int N>
	struct BSBatchRenderer_RenderPassImmediately
	{
		static void thunk(RE::BSRenderPass* pass, uint32_t technique, bool alphaTest, uint32_t renderFlags)
		{
			if (globals::shaderCache->IsEnabled() && Feature::ShouldSkipRenderPassForFeatures(pass))
				return;
			func(pass, technique, alphaTest, renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// AE inlines the persistent pass loop. Only hook an unambiguous draw.
	static std::uintptr_t FindPersistentPassListDrawCall()
	{
		constexpr std::size_t scanBytes = 0x200;
		constexpr std::size_t callSize = 5;
		const auto function = REL::RelocationID(100840, 107630).address();
		const auto target = REL::RelocationID(100854, 107644).address();

		std::uintptr_t found = 0;
		for (auto site = function; site + callSize <= function + scanBytes; ++site) {
			if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8)
				continue;
			if (site + callSize + *reinterpret_cast<const std::int32_t*>(site + 1) != target)
				continue;
			if (found)
				return 0;
			found = site;
		}
		return found;
	}

	static void InstallRenderPassHooks()
	{
		logger::info("Hooking BSBatchRenderer::RenderPassImmediately");
		// Terrain Blending and Interior Sun wrap the second call site later.
		stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately<1>>(REL::RelocationID(100877, 107673).address() + REL::Relocate(0x1E5, 0x1EE));
		stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately<2>>(REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));
		stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately<3>>(REL::RelocationID(100871, 107667).address() + REL::Relocate(0xEE, 0xED));
		NativeHooks::ReplacedBy<BSBatchRenderer_RenderPassImmediately<1>, BSBatchRenderer_RenderPassImmediately<2>, BSBatchRenderer_RenderPassImmediately<3>,
			BSBatchRenderer_RenderPassImmediately<4>>("the scene renderer's passes; the particle lights are Light Limit Fix's own port");
		if (REL::Module::IsAE()) {
			if (const auto persistentPassCall = FindPersistentPassListDrawCall(); persistentPassCall && SKSE::GetTrampoline().free_size() >= 14)
				stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately<4>>(persistentPassCall);
			else
				logger::warn("Persistent pass list hook not installed; alpha groups bypass pass skipping and particle light detection");
		}
	}

	struct BSGraphics_Renderer_Init_InitD3D
	{
		static void thunk()
		{
			RenderGraph::Engine::Native::BeforeInitD3D(_ReturnAddress(), reinterpret_cast<const void*>(func.address()));

			// Detour the pre-call Present so plugins hooking it during this call run before our HDR composite.
			const auto swapChain = CS_ENGINE_READ(Renderer, CapturePoint, RE::BSGraphics::Renderer::GetSingleton())->GetRuntimeData().renderWindows->swapChain;
			const auto originalPresent = (*reinterpret_cast<std::uintptr_t**>(swapChain))[8];

			logger::info("Calling original Init3D");

			func();

			// Native mode: the engine's fields hold the native handles (a startup error names any that does not).
			RenderGraph::Engine::Native::AfterInitD3D();
			RenderGraph::Engine::Tripwire::InstallGuestDevice();

			logger::info("Accessing render device information");
			globals::ReInit();

			if (auto* device = globals::d3d::device) {
				void* firstVFunc = (*reinterpret_cast<void***>(device))[0];
				HMODULE implModule = nullptr;
				wchar_t implPath[MAX_PATH]{};
				if (::GetModuleHandleExW(
						GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
						static_cast<LPCWSTR>(firstVFunc), &implModule) &&
					::GetModuleFileNameW(implModule, implPath, MAX_PATH) != 0) {
					logger::info("D3D11 device implemented by {}", stl::utf16_to_utf8(implPath).value_or("<unknown>"s));
				}
			}

			logger::info("Detouring virtual function tables");
			// InstallSwapChainPresentHooks installs SwapChainPresentBottom (suppression) and OMSetBlendState first.
			// IDXGISwapChain_Present is installed last so it sits above SwapChainPresentBottom and fires first of the two.
			RenderGraph::Engine::Native::PluginPresents::BeforeHook(originalPresent);
			HDRDisplay::InstallSwapChainPresentHooks(globals::d3d::swapChain, originalPresent);
			stl::detour_vfunc<8, IDXGISwapChain_Present>(globals::d3d::swapChain, originalPresent);
			RenderGraph::Engine::Native::PluginPresents::Install(globals::d3d::swapChain, originalPresent, &IDXGISwapChain_Present::thunk, &HDRDisplay::PresentBelowHooks);
			RenderGraph::Engine::Tripwire::InstallGuestSwapChain(globals::d3d::swapChain);

			auto shaderCache = globals::shaderCache;
			if (shaderCache->IsDump()) {
				stl::detour_vfunc<12, ID3D11Device_CreateVertexShader>(globals::d3d::device);
				stl::detour_vfunc<15, ID3D11Device_CreatePixelShader>(globals::d3d::device);
			}

			RenderGraph::Engine::Pipeline::InstallDeviceHooks(globals::d3d::device);

			if (RenderDoc::IsLoaded())
				stl::detour_vfunc<3, ID3D11Device_CreateBuffer>(globals::d3d::device);
			RenderGraph::Engine::Buffers::InstallDeviceHooks(globals::d3d::device);

			globals::InstallD3DHooks(globals::d3d::context);

			Vram::OwnerScope vramScope("CS/Menu");
			globals::menu->Init();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief The last call of Renderer::Init (SE 75445+0x310, AE 77226+0x9C3): BSGraphics::State's setup, after the occlusion and
	 * disjoint query pools. Installed only with CS_ORG_TRIPWIRE_GUEST=1.
	 *
	 * The engine's start, in order: the device, the render targets (BSShaderRenderTargets::Create, then State::Setup), the blend
	 * table (the InitD3D hook above, which installs the guest device and context), the depth-stencil, rasterizer and sampler
	 * tables, then the query pools here. This is the first point where the guest and every object the handles wrap exist, so the
	 * state, query and startup target handles all go in here, once, before the first frame.
	 */
	struct BSGraphics_Renderer_Init_StateSetup
	{
		static void thunk(void* a_state)
		{
			func(a_state);
			RenderGraph::Engine::Pipeline::InstallEngineHandlesOnce();
			RenderGraph::Engine::Targets::InstallHandles();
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
			// A monitor that turns off or is removed makes Windows shrink the window to what is left of the desktop, and the engine
			// answers by creating its render targets again. CS's resources are not made for that: State::Setup runs a second time
			// (about 1 GB more each time), and with Drawcall Limit Fix the game crashes recording its shadow views. Nothing the
			// player asked for changed, so the window keeps its size. Moving and minimizing still work.
			// Dragging the window frame resizes it on purpose, and keeps the size lock off. In graph modes CS owns the engine's
			// targets (Engine/Targets/EngineTargetSet.h): a new set only records shapes, so no size is locked there at all.
			const bool dragging = Upscaling::s_windowModifying.load(std::memory_order_relaxed);
			static bool s_dragLogged = false;
			if (!dragging)
				s_dragLogged = false;
			if (a_msg == WM_WINDOWPOSCHANGING && menu->initialized && !dragging && !RenderGraph::Engine::GraphMode() && !IsIconic(a_hwnd)) {
				auto* position = reinterpret_cast<WINDOWPOS*>(a_lParam);
				RECT rect{};
				if (!(position->flags & SWP_NOSIZE) && position->x > -32000 && GetWindowRect(a_hwnd, &rect) &&
					(position->cx != rect.right - rect.left || position->cy != rect.bottom - rect.top)) {
					if (!dragging || !std::exchange(s_dragLogged, true))
						logger::info("[Hooks] window kept at {}x{}, not resized to {}x{}{}", rect.right - rect.left, rect.bottom - rect.top, position->cx,
							position->cy, dragging ? " (a frame drag in a graph mode; later sizes of this drag are not logged)" : "");
					position->flags |= SWP_NOSIZE | SWP_NOMOVE;
				}
			}
			// The display timeout does not count a controller as input: the screen stays on while the game has focus.
			if (a_msg == WM_ACTIVATEAPP) {
				(void)SetThreadExecutionState(a_wParam ? ES_CONTINUOUS | ES_DISPLAY_REQUIRED : ES_CONTINUOUS);
				static const auto displayNotification = [&] {
					static constexpr GUID kConsoleDisplayState{ 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };
					return RegisterPowerSettingNotification(a_hwnd, &kConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
				}();
				(void)displayNotification;
			}
			if (a_msg == WM_POWERBROADCAST && a_wParam == PBT_POWERSETTINGCHANGE) {
				const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(a_lParam);
				// 0: off, 1: on, 2: dimmed.
				if (setting->DataLength >= sizeof(DWORD))
					Upscaling::NotifyDisplayState(*reinterpret_cast<const DWORD*>(setting->Data) != 0);
			}
			if ((a_msg == WM_KILLFOCUS || a_msg == WM_SETFOCUS) && menu->initialized) {
				menu->focusChanged = true;
			}
			// Only update atomics from the window thread; SL/FFX calls stay on the render thread.
			switch (a_msg) {
			case WM_ACTIVATEAPP:
				Upscaling::NotifyWindowFocus(a_wParam != FALSE);
				Vram::BlockTrim::NotifyFocus(a_wParam != FALSE);
				break;
			case WM_ACTIVATE:
				Upscaling::NotifyWindowFocus(LOWORD(a_wParam) != WA_INACTIVE);
				Vram::BlockTrim::NotifyFocus(LOWORD(a_wParam) != WA_INACTIVE);
				break;
			case WM_SETFOCUS:
				Upscaling::NotifyWindowFocus(true);
				Vram::BlockTrim::NotifyFocus(true);
				break;
			case WM_KILLFOCUS:
				Upscaling::NotifyWindowFocus(false);
				break;
			case WM_ENTERSIZEMOVE:
				Upscaling::NotifyWindowModifying(true);
				break;
			case WM_EXITSIZEMOVE:
				Upscaling::NotifyWindowModifying(false);
				break;
			default:
				break;
			}
			if (a_msg == WM_CLOSE) {
				globals::OnGameWindowClose();
			}
			return func(a_hwnd, a_msg, a_wParam, a_lParam);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief The engine's WindowProc asking the renderer for a new client size (WM_SIZE, WM_WINDOWPOSCHANGED, WM_DPICHANGED; SE 35635
	 * +0xA1, AE 36649 +0xA5). Native only: the engine's resize never runs. The game thread takes the window's client size and
	 * writes what game code reads of it; the render side resizes CS's resources from the snapshot's event (RenderThread).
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

	// Upload per-frame shared data, then disable scene TAA for the duration of the menu interface render.
	struct MenuManagerDrawInterfaceStart
	{
		static void thunk(int64_t a1)
		{
			// Loading screens can render the UI without a world or shadow pass.
			globals::state->DispatchSceneTransitions();
			// Native: CS's UI point turns it off around the UI's replay (Scaleform::ReplaySnapshotUi).
			if (RenderGraph::Engine::Scaleform::OwnsUiPoint())
				return func(a1);
			const bool temporal = Util::GetTemporal();
			globals::state->UpdateSharedData(false);
			Util::SetTemporal(false);
			func(a1);
			Util::SetTemporal(temporal);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_Main
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			NativeHooks::Fired<CreateRenderTarget_Main>();
			// Modify in place and restore so chained hooks keep a stable pointer.
			const auto saved = *a_properties;
			globals::state->ModifyRenderTarget(a_target, *a_properties);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// kSNOW / kSNOW_SWAP are created at R8G8B8A8_UNORM by vanilla; the snow shader
	// writes accumulated wetness/sparkle values that exceed the 8-bit range and
	// quantize into visible banding on tessellated snow. Promote to fp16 for headroom.
	struct CreateRenderTarget_Snow
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			NativeHooks::Fired<CreateRenderTarget_Snow>();
			const auto saved = *a_properties;
			a_properties->format.set(RE::BSGraphics::Format::kR16G16B16A16_FLOAT);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_SnowSwap
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			NativeHooks::Fired<CreateRenderTarget_SnowSwap>();
			const auto saved = *a_properties;
			a_properties->format.set(RE::BSGraphics::Format::kR16G16B16A16_FLOAT);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// kNORMAL_TAAMASK_SSRMASK and its swap need UAV bind because DeferredCompositeCS
	// writes vanilla-encoded normals through UAV1 (`normals.UAV` in Deferred::DeferredPasses),
	// which feeds the post-pass vanilla SSAO chain (ISSAORawAO -> ISSAOComposite). Without
	// these hooks the UAV is null, the CS write is silently dropped, and vanilla SSAO reads
	// uninitialized data and produces hard wedge-shaped shadow artifacts.
	struct CreateRenderTarget_Normals
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			NativeHooks::Fired<CreateRenderTarget_Normals>();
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
			NativeHooks::Fired<CreateRenderTarget_NormalsSwap>();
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
			NativeHooks::Fired<CreateRenderTarget_MotionVectors>();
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
			NativeHooks::Fired<CreateRenderTarget_RefractionNormals>();
			const auto saved = *a_properties;
			a_properties->copyable = true;
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// kSHADOW_MASK: Community Shaders' render target modifications (ModifyRenderTarget: UAV bind).
	struct CreateRenderTarget_ShadowMask
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			NativeHooks::Fired<CreateRenderTarget_ShadowMask>();
			const auto saved = *a_properties;
			globals::state->ModifyRenderTarget(a_target, *a_properties);
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct CreateRenderTarget_UnderwaterMask
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			NativeHooks::Fired<CreateRenderTarget_UnderwaterMask>();
			const auto saved = *a_properties;
			a_properties->copyable = true;
			func(This, a_target, a_properties);
			*a_properties = saved;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSShader__BeginTechnique_SetVertexShader
	{
		static void thunk(RE::BSGraphics::Renderer*, RE::BSGraphics::VertexShader* a_vertexShader)
		{
			auto state = globals::state;
			auto shaderCache = globals::shaderCache;

			if (!state->settingCustomShader) {
				if (shaderCache->IsEnabled()) {
					auto currentShader = state->currentShader;
					auto type = currentShader->shaderType.get();
					if (state->ShaderEnabled(type)) {
						RE::BSGraphics::VertexShader* vertexShader = shaderCache->GetVertexShader(*currentShader, state->modifiedVertexDescriptor);
						if (vertexShader) {
							RenderGraph::Engine::Flush::BindVertexShader(reinterpret_cast<ID3D11VertexShader*>(vertexShader->shader));
							state->customVertexShader = vertexShader;
							*globals::game::currentVertexShader = a_vertexShader;
							CS_ENGINE_READ(Shaders, CapturePoint, globals::game::stateUpdateFlags)->set(RE::BSGraphics::DIRTY_VERTEX_DESC);
							return;
						}
					}
				}
			}

			CS_ENGINE_READ(Shaders, CapturePoint, globals::game::stateUpdateFlags)->set(RE::BSGraphics::DIRTY_VERTEX_DESC);

			state->customVertexShader = nullptr;
			*globals::game::currentVertexShader = a_vertexShader;
			RenderGraph::Engine::Flush::BindVertexShader(reinterpret_cast<ID3D11VertexShader*>(a_vertexShader->shader));
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSShader__BeginTechnique_SetPixelShader
	{
		static void thunk(RE::BSGraphics::Renderer*, RE::BSGraphics::PixelShader* a_pixelShader)
		{
			auto state = globals::state;
			auto shaderCache = globals::shaderCache;

			if (!state->settingCustomShader) {
				if (shaderCache->IsEnabled()) {
					auto currentShader = state->currentShader;
					auto type = currentShader->shaderType.get();
					if (state->ShaderEnabled(type)) {
						RE::BSGraphics::PixelShader* pixelShader = shaderCache->GetPixelShader(*currentShader, state->modifiedPixelDescriptor);
						if (pixelShader) {
							RenderGraph::Engine::Flush::BindPixelShader(reinterpret_cast<ID3D11PixelShader*>(pixelShader->shader));
							state->customPixelShader = pixelShader;
							*globals::game::currentPixelShader = a_pixelShader;
							return;
						}
					}
				}
			}

			*globals::game::currentPixelShader = a_pixelShader;
			state->customPixelShader = nullptr;

			if (a_pixelShader)
				RenderGraph::Engine::Flush::BindPixelShader(reinterpret_cast<ID3D11PixelShader*>(a_pixelShader->shader));
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateDepthStencil_PrecipitationMask
	{
		static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::DepthStencilTargetProperties* a_properties)
		{
			NativeHooks::Fired<CreateDepthStencil_PrecipitationMask>();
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
			NativeHooks::Fired<CreateCubemapRenderTarget_Reflections>();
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
			NativeHooks::Fired<CreateDepthStencil_Reflections>();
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
			NativeHooks::Fired<TESWaterReflections_Update_Actor_GetLOSPosition>();
			auto ret = func(a_player, a_target, unk1, unk2);

			auto camera = CS_ENGINE_READ(Camera, CapturePoint, RE::PlayerCamera::GetSingleton());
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
				Diagnostics::Sections::Recovery::Closing();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	namespace CSShadersSupport
	{
		RE::BSImagespaceShader* CurrentlyDispatchedShader = nullptr;
		RE::BSComputeShader* CurrentlyDispatchedComputeShader = nullptr;
		uint32_t CurrentComputeShaderTechniqueId = 0;

		struct BSImagespaceShader_DispatchComputeShader
		{
			static void thunk(RE::BSImagespaceShader* shader, uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ)
			{
				CurrentlyDispatchedShader = shader;
				func(shader, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
				CurrentlyDispatchedShader = nullptr;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSComputeShader_Dispatch
		{
			static void thunk(RE::BSComputeShader* shader, uint32_t techniqueId, uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ)
			{
				CurrentlyDispatchedComputeShader = shader;
				CurrentComputeShaderTechniqueId = techniqueId;
				func(shader, techniqueId, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
				CurrentlyDispatchedComputeShader = nullptr;
				CurrentComputeShaderTechniqueId = 0;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Renderer_DispatchCSShader
		{
			static void thunk(RE::BSGraphics::Renderer* renderer, RE::BSGraphics::ComputeShader* shader, uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ)
			{
				// Volumetric Lighting on the render graph: the VL render's dispatches are the graph's, never D3D11's.
				auto& orgVolumetricLighting = ORGVolumetricLighting::Get();
				if (orgVolumetricLighting.TakeEngineDispatch(CurrentlyDispatchedComputeShader && CurrentlyDispatchedComputeShader->name ?
																 std::string_view(CurrentlyDispatchedComputeShader->name) :
																 std::string_view{}))
					return;

				auto state = globals::state;
				auto shaderCache = globals::shaderCache;
				auto& vl = globals::features::volumetricLighting;
				bool isVLGenerate = false;

				if (shaderCache->IsEnabled() && state->ShaderEnabled(RE::BSShader::Type::ImageSpace)) {
					RE::BSImagespaceShader* isShader = CurrentlyDispatchedShader;
					uint32_t techniqueId = CurrentComputeShaderTechniqueId;
					// The D3D11 path's VL shaders. On the ORG path the VL render's dispatches are taken above, and the VL blur's
					// call is the graph's (ORGVolumetricLighting), so none of these reach here.
					if (vl.loaded) {
						if (CurrentlyDispatchedShader == nullptr) {
							techniqueId = 0;
							if (CurrentlyDispatchedComputeShader->name == "ISVolumetricLightingGenerateCS"sv) {
								isShader = vl.GetOrCreateGenerateCS(CurrentlyDispatchedComputeShader);
								isVLGenerate = true;
								vl.SetGenerateResources(true);
							} else if (CurrentlyDispatchedComputeShader->name == "ISVolumetricLightingRaymarchCS"sv) {
								isShader = vl.GetOrCreateRaymarchCS(CurrentlyDispatchedComputeShader);
							}
						} else if (CurrentlyDispatchedComputeShader->name == "ISVolumetricLightingBlurHCS"sv) {
							techniqueId = 0;
							isShader = vl.GetOrCreateBlurHCS(CurrentlyDispatchedComputeShader);
							vl.SetDimensionsCB();
							vl.SetGroupCountsHCS(threadGroupCountX, threadGroupCountY);
						} else if (CurrentlyDispatchedComputeShader->name == "ISVolumetricLightingBlurVCS"sv) {
							techniqueId = 0;
							isShader = vl.GetOrCreateBlurVCS(CurrentlyDispatchedComputeShader);
							vl.SetDimensionsCB();
							vl.SetGroupCountsVCS(threadGroupCountX, threadGroupCountY);
						}
					}
					if (isShader != nullptr) {
						if (auto* computeShader = shaderCache->GetComputeShader(*isShader, techniqueId)) {
							shader = computeShader;
						}
					}
				}
				func(renderer, shader, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
				if (isVLGenerate)
					vl.SetGenerateResources(false);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void PatchMemory(uintptr_t Address, const uint8_t* Data, size_t Size)
	{
		DWORD d = 0;
		VirtualProtect(reinterpret_cast<LPVOID>(Address), Size, PAGE_EXECUTE_READWRITE, &d);

		for (uintptr_t i = Address; i < (Address + Size); i++) {
			*reinterpret_cast<volatile uint8_t*>(i) = *Data++;
		}

		VirtualProtect(reinterpret_cast<LPVOID>(Address), Size, d, &d);
		FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPVOID>(Address), Size);
	}

	void PatchMemory(uintptr_t Address, std::initializer_list<uint8_t> Data)
	{
		PatchMemory(Address, Data.begin(), Data.size());
	}

	struct BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights
	{
		static void thunk(RE::BSGraphics::PixelShader* PixelShader, RE::BSRenderPass* Pass, DirectX::XMMATRIX& Transform, uint32_t LightCount, uint32_t ShadowLightCount, float WorldScale, uint32_t)
		{
			if (globals::features::lightLimitFix.loaded)
				globals::features::lightLimitFix.BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(Pass);
			else
				func(PixelShader, Pass, Transform, LightCount, ShadowLightCount, WorldScale, 0);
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
			NativeHooks::Fired<BSImageSpace_Init_IBLF>();
			auto* enableIBLF = reinterpret_cast<bool*>(REL::RelocationID(513510, 391362).address());
			*enableIBLF = false;

			func(a1, a2, a3, a4, a5, a6, a7);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Installs hooks, detours, and memory patches for graphics, input, and rendering subsystems.
	 *
	 * Sets up function hooks and virtual method overrides for shader management, input polling, rendering pipeline stages, compute shader dispatch, material setup, batch rendering, and window procedure handling. Applies memory patches to adjust render pass cache sizes and offsets. Installs additional update hooks for frame timing and Reflex frame pacing where applicable.
	 */
	void Install()
	{
		D3DX9MathUpgrade::Install();

		logger::info("Hooking BSImageSpace::Init::IBLF");
		stl::detour_thunk<BSImageSpace_Init_IBLF>(REL::RelocationID(100480, 107198));
		NativeHooks::Reached<BSImageSpace_Init_IBLF>();

		// This input hook also drives per-frame Reflex update (see BSInputDeviceManager_PollInputDevices::thunk).
		logger::info("Hooking BSInputDeviceManager::PollInputDevices");
		stl::write_thunk_call<BSInputDeviceManager_PollInputDevices>(REL::RelocationID(67315, 68617).address() + REL::Relocate(0x7B, 0x7B));
		StallProbe::InstallLookHops();
		stl::detour_thunk<DirectInput_ReadBuffered>(REL::RelocationID(67376, 68678));

		logger::info("Hooking BSShader::LoadShaders");
		stl::detour_thunk<BSShader_LoadShaders>(REL::RelocationID(101339, 108326));
		NativeHooks::Reached<BSShader_LoadShaders>();

		logger::info("Hooking BSShader::BeginTechnique");
		stl::detour_thunk<BSShader_BeginTechnique>(REL::RelocationID(101341, 108328));

		stl::write_thunk_call<BSShader__BeginTechnique_SetVertexShader>(REL::RelocationID(101341, 108328).address() + REL::Relocate(0xC3, 0xD5));
		stl::write_thunk_call<BSShader__BeginTechnique_SetPixelShader>(REL::RelocationID(101341, 108328).address() + REL::Relocate(0xD7, 0xEB));
		NativeHooks::ReplacedBy<BSShader_BeginTechnique, BSShader__BeginTechnique_SetVertexShader, BSShader__BeginTechnique_SetPixelShader>(
			"the scene renderer and the native draw ports, which make their pipelines from the descriptors");

		logger::info("Hooking BSGraphics::SetDirtyStates");
		stl::detour_thunk<BSGraphics_SetDirtyStates>(REL::RelocationID(75580, 77386));
		NativeHooks::ReplacedBy<BSGraphics_SetDirtyStates>("the native pipelines, which hold the state");

		logger::info("Hooking BSBatchRenderer::RenderPassImmediately (next-pass prefetch)");
		stl::detour_thunk<BSBatchRenderer_RenderPassImmediately1>(REL::RelocationID(100854, 107644));
		NativeHooks::NotNeeded<BSBatchRenderer_RenderPassImmediately1>("it only prefetches the engine's next render pass");

		Vram::Debug::InstallGameHooks();
		TextureStreaming::Census::InstallGameHooks();
		TextureStreaming::InstallGameHooks();
		// The engine-on-graph subsystems' game hooks.
		RenderGraph::Engine::InstallGameHooks();

		InstallRenderPassHooks();

		logger::info("Hooking BSGraphics::Renderer::InitD3D");
		stl::write_thunk_call<BSGraphics_Renderer_Init_InitD3D>(REL::RelocationID(75595, 77226).address() + REL::Relocate(0x50, 0x2BC));
		if (RenderGraph::Mode::Guest()) {
			logger::info("Hooking BSGraphics::Renderer::CreateDeviceAndSwapChain (guest handles before plugins read the device)");
			stl::detour_thunk<BSGraphics_Renderer_CreateDeviceAndSwapChain>(REL::RelocationID(75589, 77396));
			logger::info("Hooking the end of BSGraphics::Renderer::Init (engine handles after the guest device)");
			stl::write_thunk_call<BSGraphics_Renderer_Init_StateSetup>(REL::RelocationID(75445, 77226).address() + REL::Relocate(0x310, 0x9C3));
		}

		logger::info("Hooking WndProcHandler");
		stl::write_thunk_call<RegisterClassA_Hook, 6>(REL::VariantID(75591, 77226, 0xDC4B90).address() + REL::VariantOffset(0x8E, 0x15C, 0x99).offset());
		// The call is at +0xA5 on AE 1.6.1170 and 1.7.104 (where the function it calls has a new Address Library id, 524254).
		if (!REL::Module::IsVR() && RenderGraph::Engine::Native::Requested() && Util::Runtime::Gate("native window resize request", Util::Runtime::kAll)) {
			logger::info("Hooking WindowProc's window resize request (native: a snapshot event)");
			stl::write_thunk_call<WindowProc_RequestWindowResize>(REL::RelocationID(35635, 36649).address() + REL::Relocate(0xA1, 0xA5));
		}

		logger::info("Hooking BSShaderRenderTargets::Create");
		stl::detour_thunk<BSShaderRenderTargets_Create>(REL::RelocationID(100458, 107175));
		NativeHooks::Reached<BSShaderRenderTargets_Create>();

		logger::info("Hooking BSShaderRenderTargets::Create::CreateRenderTarget(s)");
		stl::write_thunk_call<CreateRenderTarget_Main>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x3F0, 0x3F3));
		stl::write_thunk_call<CreateRenderTarget_Snow>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x406, 0x409));
		stl::write_thunk_call<CreateRenderTarget_SnowSwap>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x41C, 0x41F));
		stl::write_thunk_call<CreateRenderTarget_Normals>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x458, 0x45B));
		stl::write_thunk_call<CreateRenderTarget_NormalsSwap>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x46B, 0x46E));
		stl::write_thunk_call<CreateRenderTarget_MotionVectors>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x4F0, 0x4EF));

		stl::write_thunk_call<CreateRenderTarget_RefractionNormals>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x503, 0x502));
		{
			// The call creating kSHADOW_MASK: `lea edx, [rdi + 0x12]`, `lea rcx, [the manager]`, then the call (verified on AE; SE's offset assumed one past, as the
			// refraction normals' call is). Skipped, logged, when the bytes are not that.
			const std::uintptr_t call = REL::RelocationID(100458, 107175).address() + REL::Relocate(0x555, 0x554);
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(call);
			if (bytes[-10] == 0x8D && bytes[-9] == 0x57 && bytes[-8] == 0x12 && bytes[0] == 0xE8)
				stl::write_thunk_call<CreateRenderTarget_ShadowMask>(call);
			else
				logger::warn("BSShaderRenderTargets::Create: the kSHADOW_MASK call is not where expected; the shadow mask stays without UAV access");
		}
		stl::write_thunk_call<CreateRenderTarget_UnderwaterMask>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xB19, 0xB19));

		stl::write_thunk_call<CreateDepthStencil_PrecipitationMask>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x1245, 0x123B));
		stl::write_thunk_call<CreateCubemapRenderTarget_Reflections>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xA25, 0xA25));
		stl::write_thunk_call<CreateDepthStencil_Reflections>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xA59, 0xA59));
		NativeHooks::Reached<CreateRenderTarget_Main, CreateRenderTarget_Snow, CreateRenderTarget_SnowSwap, CreateRenderTarget_Normals, CreateRenderTarget_NormalsSwap,
			CreateRenderTarget_MotionVectors, CreateRenderTarget_RefractionNormals, CreateRenderTarget_ShadowMask, CreateRenderTarget_UnderwaterMask,
			CreateDepthStencil_PrecipitationMask, CreateCubemapRenderTarget_Reflections, CreateDepthStencil_Reflections>();

		stl::write_thunk_call<Main_Update>(REL::RelocationID(35551, 36544).address() + REL::Relocate(0x11F, 0x160));

		// The frame snapshot's publication point (and the cadence test mode): Main::Update's call of Main::DrawFrame.
		Snapshot::InstallHooks();
		// Other plugins' draws on the engine's context, in guest mode: the main thread's list ends at the update's end.
		RenderGraph::Engine::Tripwire::ForeignDraws::Install();
		// The queue the UI's engine and game writes go through, then the game view the menus read (scene settings use it without
		// the CS Editor too).
		GameThread::Install();
		EditorWindow::InstallGameTick();

		logger::info("Hooking BSImagespaceShader");
		stl::detour_thunk<CSShadersSupport::BSImagespaceShader_DispatchComputeShader>(REL::RelocationID(100952, 107734));
		stl::write_vfunc<0x1, WaterBlendHistory::BSImagespaceShader_Render>(RE::VTABLE_BSImagespaceShaderISWaterBlend[3]);
		NativeHooks::ReplacedBy<CSShadersSupport::BSImagespaceShader_DispatchComputeShader>("the ImageSpace ports (EnginePorts/ImageSpace)");
		NativeHooks::ReplacedBy<WaterBlendHistory::BSImagespaceShader_Render>("the water blend (NativePost::RunWaterBlend)");

		LegacyGraphicsCompatibility::Install();

		logger::info("Hooking BSComputeShader");
		stl::write_vfunc<0x02, CSShadersSupport::BSComputeShader_Dispatch>(RE::VTABLE_BSComputeShader[0]);

		logger::info("Hooking Renderer::DispatchCSShader");
		stl::detour_thunk<CSShadersSupport::Renderer_DispatchCSShader>(REL::RelocationID(75532, 77329));
		NativeHooks::ReplacedBy<CSShadersSupport::BSComputeShader_Dispatch, CSShadersSupport::Renderer_DispatchCSShader>("the ImageSpace ports (EnginePorts/ImageSpace)");

		logger::info("Hooking TESWaterReflections::Update_Actor::GetLOSPosition for Sky Reflection Fix");
		stl::write_thunk_call<TESWaterReflections_Update_Actor_GetLOSPosition>(REL::RelocationID(31373, 32160).address() + REL::Relocate(0x1AD, 0x1CA));
		NativeHooks::Reached<TESWaterReflections_Update_Actor_GetLOSPosition>("water whose reflections update");

		logger::info("Hooking weather extensions");
		stl::detour_thunk<WeatherExtensions::Precipitation_Restore>(REL::RelocationID(25640, 26181));
		stl::detour_thunk<WeatherExtensions::Sky_UpdateColors>(REL::RelocationID(25686, 26233));
		stl::detour_thunk<WeatherExtensions::Sky_UpdateWeather>(REL::RelocationID(25684, 26231));
		stl::detour_thunk<WeatherExtensions::Sky_SetDirectionalAmbientColors>(REL::RelocationID(98989, 105643));
		NativeHooks::Reached<WeatherExtensions::Precipitation_Restore>("a weather with rain or snow");
		NativeHooks::Reached<WeatherExtensions::Sky_UpdateColors, WeatherExtensions::Sky_UpdateWeather, WeatherExtensions::Sky_SetDirectionalAmbientColors>("a cell with a sky");

		logger::info("Hooking MenuManager::DrawInterfaceStart for menu TAA");
		stl::detour_thunk<MenuManagerDrawInterfaceStart>(REL::RelocationID(79947, 82084));
		NativeHooks::ReplacedBy<MenuManagerDrawInterfaceStart>("the interface point (Scaleform::ReplaySnapshotUi)");

		logger::info("Installing SetupGeometry hooks");
		stl::write_vfunc<0x6, LightingExtensions::BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		stl::write_vfunc<0x6, EffectExtensions::BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
		stl::write_vfunc<0x6, SkyExtensions::BSSkyShader_SetupGeometry>(RE::VTABLE_BSSkyShader[0]);
		stl::write_thunk_call<GrassExtensions::BSGrassShaderProperty_ctor>(REL::RelocationID(15214, 15383).address() + Util::VersionedRelocation::Select(0x45B, 0x4F5, 0x4FD));
		stl::write_vfunc<0x6, GrassExtensions::BSGrassShader_SetupGeometry>(RE::VTABLE_BSGrassShader[0]);
		stl::write_vfunc<0x6, PostProcessingExtensions::BSParticleShader_SetupGeometry>(RE::VTABLE_BSParticleShader[0]);
		stl::write_vfunc<0x7, PostProcessingExtensions::BSParticleShader_RestoreGeometry>(RE::VTABLE_BSParticleShader[0]);
		NativeHooks::ReplacedBy<LightingExtensions::BSLightingShader_SetupGeometry, EffectExtensions::BSEffectShader_SetupGeometry>(
			"the object records and descriptors (Scene/Coordinator/AccumulatePhase.cpp)");
		NativeHooks::ReplacedBy<SkyExtensions::BSSkyShader_SetupGeometry>("the sky draws (Features/Sky/SkyNative.cpp)");
		NativeHooks::ReplacedBy<GrassExtensions::BSGrassShader_SetupGeometry>("the grass draws (Features/Grass)");
		NativeHooks::ReplacedBy<PostProcessingExtensions::BSParticleShader_SetupGeometry, PostProcessingExtensions::BSParticleShader_RestoreGeometry>(
			"the particle and precipitation draws (Features/Particles, Features/Precipitation)");
		NativeHooks::Reached<GrassExtensions::BSGrassShaderProperty_ctor>("a cell with grass");

		logger::info("Installing post-processing hooks");
		// CS's own post chain calls RenderGraph::Engine::TonemapCallSite itself.
		if (!RenderGraph::Engine::GraphMode()) {
			stl::write_thunk_call<PostProcessingExtensions::Main_HDRTonemapBlendCinematic_Render>(REL::RelocationID(99023, 105674).address() + REL::Relocate(0x1EA, 0x178));
			if (REL::Module::IsSE())
				stl::write_thunk_call<PostProcessingExtensions::Main_HDRTonemapBlendCinematic_Render>(REL::RelocationID(99023, 105674).address() + REL::Relocate(0x230, 0x178));
		}

		// Patch render space in BSLightingShader::SetupGeometry to always use world space
		// The variable updateEyePosition is set to 1 when not skinned. By patching to be 0 it will always use world space
		// We offset from the base address of the containing function to the start of the patch
		{
			logger::info("Patching BSLightingShader::SetupGeometry::updateEyePosition");
			auto setupGeometryUpdateRenderSpace = REL::RelocationID(100565, 107300).address();

			if (REL::Module::IsAE()) {
				std::uint8_t patch[] = { 0x41, 0x83, 0xE7, 0x00 };  // and r15d, 0
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x71, patch, sizeof(patch));
			} else {
				std::uint8_t patch1[] = { 0x83, 0xE0, 0x00 };  // and eax, 0
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x73, patch1, sizeof(patch1));

				std::uint8_t patch2[] = { 0x45, 0x31, 0xC9 };  // xor r9d, r9d (zeros r9d)
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x36D, patch2, sizeof(patch2));

				std::uint8_t patch3[] = { 0x45, 0x31, 0xC0 };  // xor r8d, r8d (zeros r8d)
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x378, patch3, sizeof(patch3));
			}
		}

		stl::write_thunk_call<BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights>(REL::RelocationID(100565, 107300).address() + Util::VersionedRelocation::Select(0x523, 0xB0E, 0xB30));
		NativeHooks::ReplacedBy<BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights>("the point light table (Features/LocalLights)");
	}

	void InstallEarlyHooks()
	{
		// Before the game makes its window, which takes the focus and confines the cursor as it opens.
		Input::CursorGate::Install();

		// Aftermath installs itself into the driver at device creation, so it has to be armed
		// before DXVK brings a Vulkan device up. Arming it later collects nothing, silently.
		Aftermath::Enable();

		// Load DXVK before the game creates its D3D11 device.
		const bool nativeMode = DxvkLoader::NativeModeRequested();
		// CS_ORG_NATIVE=1 loads no DXVK either; its checks fail the start on anything that still needs it.
		const bool orgNative = RenderGraph::Engine::Native::Requested();
		const bool dxvkLoaded = DxvkLoader::Load();
		if (orgNative)
			RenderGraph::Engine::Native::CheckStartup();
		if (!nativeMode && !orgNative && !dxvkLoaded) {
			stl::report_and_fail(
				"Community Shaders could not load its bundled DXVK renderer (dxvk_d3d11.dll / dxvk_dxgi.dll) "
				"from Data/SKSE/Plugins/CommunityShaders/bin. Reinstall Community Shaders or verify the files exist."sv);
		}
		// AMD's counter library must exist before the device (D3D11) or its queues (Vulkan), and DXVK's device must enable its
		// driver extensions: both happen here or not at all (only when a capture is asked for at startup).
		GpuCounters::BeforeDeviceCreation();
		if (nativeMode)
			logger::info("[Native] CS_NATIVE_D3D11=1: no DXVK, using system d3d11/dxgi; upscaling runs on D3D11 (DLSS through Streamline, FSR through FidelityFX)");

		if (!globals::features::upscaling.loaded) {
			logger::info("Hooking D3D11CreateDeviceAndSwapChain");
			const auto iatOriginal = SKSE::PatchIAT(hk_D3D11CreateDeviceAndSwapChain, "d3d11.dll", "D3D11CreateDeviceAndSwapChain");
			*(uintptr_t*)&ptrD3D11CreateDeviceAndSwapChain = dxvkLoaded ?
			                                                     reinterpret_cast<uintptr_t>(DxvkLoader::GetD3D11CreateDeviceAndSwapChain()) :
			                                                     iatOriginal;
			// The IAT patch alone does not survive RenderDoc; see RedirectImportCallSites.
			Util::RedirectImportCallSites(::GetModuleHandleW(nullptr), "d3d11.dll", "D3D11CreateDeviceAndSwapChain",
				reinterpret_cast<void*>(&hk_D3D11CreateDeviceAndSwapChain));
		}

		logger::info("Hooking CreateDXGIFactory");
		const auto dxgiOriginal = SKSE::PatchIAT(hk_CreateDXGIFactory, "dxgi.dll", "CreateDXGIFactory");
		*(uintptr_t*)&ptrCreateDXGIFactory = dxvkLoaded ?
		                                         reinterpret_cast<uintptr_t>(DxvkLoader::GetCreateDXGIFactory()) :
		                                         dxgiOriginal;
		Util::RedirectImportCallSites(::GetModuleHandleW(nullptr), "dxgi.dll", "CreateDXGIFactory",
			reinterpret_cast<void*>(&hk_CreateDXGIFactory));
	}
}
