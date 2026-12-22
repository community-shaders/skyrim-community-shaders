#include "Hooks.h"

#include "ShaderTools/BSShaderHooks.h"
#include "ShaderTools/LegacyGraphicsCompatibility.h"
#include "Utils/ExternalEmittance.h"
#include "Utils/VersionedRelocation.h"

#include "Aftermath.h"
#include "D3DX9MathUpgrade.h"
#include "DxvkLoader.h"
#include "EngineFix.h"
#include "Feature.h"
#include "Globals.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Util.h"
#include "Utils/ShaderDescriptor.h"
#include "VanillaBinding.h"

#include "CSEditor/SceneManager/WeatherTransition.h"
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
#include "Features/RemoteControl/NvPerf.h"
#include "Features/RenderDoc.h"
#include "Features/ScreenshotFeature.h"
#include "Features/Skin.h"
#include "Features/SkySync.h"
#include "Features/Upscaling.h"
#include "Features/PerformanceOverlay.h"
#include "Features/Upscaling/DXVKInterop.h"
#include "Features/Upscaling/Streamline.h"
#include "Features/VolumetricLighting.h"
#include "Features/WindFeature.h"
#include "Wind.h"

#include <xmmintrin.h>
#include <unordered_map>

namespace
{
	using ShaderBytecode = std::vector<std::uint8_t>;

	std::unordered_map<void*, std::shared_ptr<const ShaderBytecode>> ShaderBytecodeMap;
	std::mutex ShaderBytecodeMutex;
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
		if ((shaderCache->IsDiskCache() && !shaderCache->backgroundCompilation) || shaderCache->IsDump()) {
			if (shaderCache->IsDiskCache() && !shaderCache->backgroundCompilation) {
				Feature::ForEachLoadedFeature("GenerateShaderPermutations", [shader](Feature* feature) {
					feature->GenerateShaderPermutations(shader);
				});
				EngineFix::GenerateAllShaderPermutations(shader);
			}

			for (const auto& entry : shader->vertexShaders) {
				if (entry->shader && shaderCache->IsDump()) {
					if (const auto bytecode = GetShaderBytecode(entry->shader)) {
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
					if (const auto bytecode = GetShaderBytecode(entry->shader)) {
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
			globals::d3d::context->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(vertexShader->shader), NULL, NULL);
			state->customVertexShader = vertexShader;
			*globals::game::currentVertexShader = vertexShader;
			globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_VERTEX_DESC);
			if (skipPixelShader) {
				pixelShader = nullptr;
			}
			*globals::game::currentPixelShader = pixelShader;
			state->customPixelShader = pixelShader;
			if (pixelShader)
				globals::d3d::context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(pixelShader->shader), NULL, NULL);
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
			auto& renderTargets = globals::game::shadowState->GetRuntimeData().renderTargets;

			// Clear stale coverage left by discarded non-water pixels
			const float clearColor[4] = { 0.f, 0.f, 0.f, 0.f };
			const auto target = renderTargets[1];
			globals::d3d::context->ClearRenderTargetView(
				REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[target].RTV),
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
			const auto previous = *geometry;
			func(geometry, data, cubeSize, density);
			if (previous != *geometry) {
				auto* sky = RE::Sky::GetSingleton();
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
				globals::features::effects11.CheckCommonData();
				if (globals::features::effects11.enableEffect) {
					// The engine passes Sky's own cube by reference, so overriding in place would
					// compound on every call Sky has not recomputed colors for.
					Effects11::DirectionalAmbientColors overridden = DirectionalAmbientColors;
					globals::features::effects11.OverrideAmbientLighting(overridden);
					if (auto* sky = globals::game::sky; sky && &DirectionalAmbientColors.directionalAmbientColors[0][0] == &sky->directionalAmbientColors[0][0])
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
			auto* state = globals::state;
			const auto input = static_cast<RE::RENDER_TARGET>(a3);
			const auto output = static_cast<RE::RENDER_TARGET>(a4);

			// Effects11 replaces the pass outright; when it does, the vanilla call is skipped
			// and HandlePostProcessing fixes up the render-target state the pass would have set.
			if (state->HandlePostProcessing(input, output))
				return;

			auto& postProcessing = globals::features::postProcessing;
			const bool renderToUI = state->permutationData.RenderToUI;
			const bool previousFallback = state->IsPostProcessingFallback();
			const auto fallback = postProcessing.loaded ? postProcessing.PreProcess(input) : std::nullopt;
			state->SetPostProcessingFallback(fallback.has_value());
			// On failure the scene is still in its original target. Refraction may
			// have routed it through kMAIN_COPY independently of the hook input.
			const auto source = fallback && *fallback != output ? static_cast<uint32_t>(*fallback) : a3;
			func(a1, a2, source, a4, a5);
			if (renderToUI)
				state->SetPostProcessingFallback(previousFallback);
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
			const float gustSetting = globals::features::wind.GetPrecipitationGust();
			const bool shifts = globals::features::wind.ShiftsActive();
			const bool active = gustSetting > 0.0f || shifts;
			// Once an offset has built up it stays applied when both settings are turned off (only its growth stops), so the
			// snow and rain pattern does not jump. Before any offset exists, nothing runs while both are off.
			static bool hasOffset = false;
			if ((active || hasOffset) && !REL::Module::IsVR() && Pass && Pass->shaderProperty) {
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
						constexpr double kPrecipGustSpeed = 1500.0;  // world units per second at a full gust and setting 1
						// One step per frame and emitter type, in game time (0 while paused).
						static std::uint32_t lastFrame[2] = { UINT32_MAX, UINT32_MAX };
						static double step[2][2]{};   // this frame's added displacement per type, x and y
						static double extra[2][2]{};  // integrated added displacement per type, x and y
						const auto frame = globals::state->frameCount;
						const int type = candidate->emitterType == RE::BSParticleShaderEmitter::EMITTER_TYPE::kRain ? 1 : 0;
						const double cubeSize = std::max(static_cast<double>(cube->cubeSize), 1.0);
						if (frame != lastFrame[type]) {
							lastFrame[type] = frame;
							// CS's pause-aware clock, so snow and rain stop in menus, the console and the map like the engine's own.
							static double lastTime[2] = { -1.0, -1.0 };
							const double now = globals::state ? static_cast<double>(globals::state->timer) : 0.0;
							const double dt = lastTime[type] < 0.0 ? 0.0 : std::clamp(now - lastTime[type], 0.0, 0.1);
							lastTime[type] = now;
							const auto& wind = Wind::Get();
							// Shift: the engine's own horizontal wind for this emitter, turned by the shift angle and scaled by the
							// shift speed, minus the engine's wind. With no shift this is zero.
							double vx = 0.0, vy = 0.0;
							if (shifts) {
								const double wx = cube->windVelocity.x, wy = cube->windVelocity.y;
								const double c = std::cos(wind.rawAngleOffset), sn = std::sin(wind.rawAngleOffset);
								const double scale = wind.rawSpeedScale;
								vx = (wx * c - wy * sn) * scale - wx;
								vy = (wx * sn + wy * c) * scale - wy;
							}
							// Gated by the weather's wind speed, so still snow and windless drizzle stay calm: snow fades in from
							// 0.3 to 0.6 (the shifts' snow gate), rain from a lower 0.1 to 0.3 (rain is pushed in moderate wind too).
							const double lo = type == 1 ? 0.1 : 0.3, hi = type == 1 ? 0.3 : 0.6;
							const double t = std::clamp((wind.baseSpeed - lo) / (hi - lo), 0.0, 1.0);
							const double gate = t * t * (3.0 - 2.0 * t);
							const double push = gustSetting * gate * std::clamp(Wind::GetCameraGust(), 0.0f, 1.0f) * kPrecipGustSpeed;
							vx += wind.rawDirection.x * push;
							vy += wind.rawDirection.y * push;
							if (!std::isfinite(vx) || !std::isfinite(vy) || !active)
								vx = vy = 0.0;  // with both settings off, keep the built-up offset but add nothing to it
							else
								hasOffset = true;
							step[type][0] = vx * dt;
							step[type][1] = vy * dt;
							// Kept unwrapped: two emitters of a type (outgoing and incoming weather) can share it with different cube
							// sizes, and wrapped() below wraps per draw with that draw's own cube size.
							extra[type][0] += step[type][0];
							extra[type][1] += step[type][1];
						}
						// The shader wraps each axis with a signed fmod over the cube size, so the added offset must keep the
						// sign of the engine's offset on that axis; shifting by whole cubes is invisible.
						const auto wrapped = [cubeSize](double a_extra, float a_engine) {
							double e = std::fmod(a_extra, cubeSize);
							if (e < 0.0)
								e += cubeSize;
							return static_cast<float>(a_engine < 0.0f ? e - cubeSize : e);
						};
						savedComposite = cube->compositeOffsetVector;
						savedFrameVelocity = cube->frameVelocityVector;
						cube->compositeOffsetVector.x += wrapped(extra[type][0], savedComposite.x);
						cube->compositeOffsetVector.y += wrapped(extra[type][1], savedComposite.y);
						cube->frameVelocityVector.x += static_cast<float>(step[type][0]);
						cube->frameVelocityVector.y += static_cast<float>(step[type][1]);
					}
				}
			}
			func(This, Pass, RenderFlags);
			if (cube) {
				cube->compositeOffsetVector = savedComposite;
				cube->frameVelocityVector = savedFrameVelocity;
			}
			if (globals::features::realRain.loaded)
				globals::features::realRain.ModifyParticle(Pass);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSParticleShader_RestoreGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
		{
			// Before the engine restores its state, while the rain draw's targets and occlusion map are still bound
			if (globals::features::realRain.loaded) {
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
		// Nsight Perf passes span one frame's rendering: ended before the overlay and Present, begun after.
		NvPerf::OnPresentBegin();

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
		streamline->SetPCLMarker(Streamline::PclMarker::PresentStart);

		HRESULT retval = globals::features::hdrDisplay.HandleSwapChainPresent(
			This,
			SyncInterval,
			Flags,
			[&](IDXGISwapChain* swapChain, UINT syncInterval, UINT presentFlags) {
				return globals::features::upscaling.PresentWithFrameGeneration(
					swapChain, syncInterval, presentFlags,
					[&](IDXGISwapChain* sc, UINT si, UINT f) { return func(sc, si, f); });
			});

		streamline->SetPCLMarker(Streamline::PclMarker::PresentEnd);

		auto* dxvk = DXVKInterop::GetSingleton();
		const bool presentSucceeded = SUCCEEDED(retval);
		if (presentSucceeded)
			dxvk->RefreshPresenterSurfaceState();
		streamline->CaptureDLSSGPresentState();

		// Collect the overlay's frame metrics here rather than from its draw path, so hiding the
		// overlay does not stop measurement and then feed the whole hidden interval back as a
		// single frame. Cheap, and self-limiting to once per game frame.
		globals::features::performanceOverlay.UpdateMetrics();

		// Ground-truth present rate. The overlay's numbers only exist while it is being drawn, so
		// when the question is "why does the frame rate never exceed the refresh rate" there was
		// nothing measured anywhere. This counts real presents through the hook, which is the
		// rendered rate; multiply by the frame-generation multiplier for the displayed rate.
		if (presentSucceeded) {
			using clock = std::chrono::steady_clock;
			static clock::time_point s_rateStart = clock::now();
			static uint32_t s_rateFrames = 0u;
			++s_rateFrames;
			const auto now = clock::now();
			const double elapsed = std::chrono::duration<double>(now - s_rateStart).count();
			if (elapsed >= 5.0) {
				auto& up = globals::features::upscaling;
				const uint32_t mult = streamline->GetFrameGenerationMultiplier();
				const double rendered = double(s_rateFrames) / elapsed;
				// Report the generation multiplier, do not multiply by it. DLSSGState's
				// numFramesActuallyPresented is a per-query count that alternates 1/2, so folding it
				// into a "displayed" figure produced readings that looked like frame generation had
				// stopped when it had not.
				logger::info("[Perf] rendered {:.1f} fps | lastGenMultiplier={} | fg={} method={} syncInterval={}",
					rendered, mult,
					up.IsFrameGenerationActive() ? "on" : "off",
					up.GetFrameGenMethod() == Upscaling::FrameGenMethod::kDLSSG ? "DLSS-G" : "FSR-FG",
					SyncInterval);
				s_rateStart = now;
				s_rateFrames = 0u;
			}
		}

		// After Present (upstream #2354): frameCount and every feature's Reset (DCLF's EndFrame among them) belong to the frame just presented.
		globals::state->Reset();

		FrameRecorder::OnPresentEnd();

		NvPerf::OnPresentEnd();

		TracyD3D11Collect(globals::state->tracyCtx);

		return retval;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

decltype(&CreateDXGIFactory) ptrCreateDXGIFactory;

HRESULT WINAPI hk_CreateDXGIFactory(REFIID, void** ppFactory)
{
	return ptrCreateDXGIFactory(__uuidof(IDXGIFactory4), ppFactory);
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
	DXGI_ADAPTER_DESC adapterDesc;
	pAdapter->GetDesc(&adapterDesc);
	globals::state->SetAdapterDescription(adapterDesc.Description);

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

struct ID3D11Device_CreateSamplerState
{
	static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, D3D11_SAMPLER_DESC* pSamplerDesc, ID3D11SamplerState** ppSamplerState)
	{
		// Limit Anisotropy to 8x for performance
		D3D11_SAMPLER_DESC descCopy = *pSamplerDesc;  // make a copy, pSamplerDesc is supposed to be immutable
		descCopy.MaxAnisotropy = std::min(descCopy.MaxAnisotropy, 8u);
		return func(This, &descCopy, ppSamplerState);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/** @brief Nulls the output buffer on failure like the native runtime; RenderDoc leaves it untouched and the game uses it unchecked (e.g. zero-triangle skin partitions). */
struct ID3D11Device_CreateBuffer
{
	static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, const D3D11_BUFFER_DESC* pDesc, const D3D11_SUBRESOURCE_DATA* pInitialData, ID3D11Buffer** ppBuffer)
	{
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
	static inline Util::GameSetting iNumFocusShadow{ "Number of Focus Shadows (INI)",
		"Controls the number of focus shadows.",
		static_cast<uintptr_t>(0), 4, 0, 4 };

	static void thunk()
	{
		Util::SetGameSettingValue<std::int32_t>("iNumFocusShadow:Display", iNumFocusShadow, 0);
		if (globals::features::hdrDisplay.loaded)
			globals::features::hdrDisplay.PreCreateRenderTargets();
		func();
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

struct BSInputDeviceManager_PollInputDevices
{
	static void thunk(RE::BSTEventSource<RE::InputEvent*>* a_dispatcher, RE::InputEvent* const* a_events)
	{
		{
			auto& upscaling = globals::features::upscaling;
			const bool wantReflex = upscaling.GetEffectiveReflex();
			const double renderedFpsLimit = upscaling.GetRenderedFrameRateLimit();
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

		// The menu is open, eat all keypresses; during active flying preview, let input reach the game for movement/camera
		if (blockedDevice && menu->ShouldSwallowInput() && !menu->IsPreviewFlying()) {
			constexpr RE::InputEvent* const dummy[] = { nullptr };
			func(a_dispatcher, dummy);
			return;
		}

		func(a_dispatcher, a_events);
		globals::features::screenshotFeature.SuppressVanillaMultiScreenshot();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

namespace Hooks
{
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
			// Detour the pre-call Present so plugins hooking it during this call run before our HDR composite.
			const auto swapChain = RE::BSGraphics::Renderer::GetSingleton()->GetRuntimeData().renderWindows->swapChain;
			const auto originalPresent = (*reinterpret_cast<std::uintptr_t**>(swapChain))[8];

			logger::info("Calling original Init3D");

			func();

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
			HDRDisplay::InstallSwapChainPresentHooks(globals::d3d::swapChain, originalPresent);
			stl::detour_vfunc<8, IDXGISwapChain_Present>(globals::d3d::swapChain, originalPresent);

			auto shaderCache = globals::shaderCache;
			if (shaderCache->IsDump()) {
				stl::detour_vfunc<12, ID3D11Device_CreateVertexShader>(globals::d3d::device);
				stl::detour_vfunc<15, ID3D11Device_CreatePixelShader>(globals::d3d::device);
			}

			stl::detour_vfunc<23, ID3D11Device_CreateSamplerState>(globals::d3d::device);

			if (RenderDoc::IsLoaded())
				stl::detour_vfunc<3, ID3D11Device_CreateBuffer>(globals::d3d::device);

			globals::InstallD3DHooks(globals::d3d::context);

			globals::menu->Init();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct WndProcHandler_Hook
	{
		static LRESULT thunk(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam)
		{
			auto menu = globals::menu;
			if ((a_msg == WM_KILLFOCUS || a_msg == WM_SETFOCUS) && menu->initialized) {
				menu->focusChanged = true;
			}
			// Only update atomics from the window thread; SL/FFX calls stay on the render thread.
			switch (a_msg) {
			case WM_ACTIVATEAPP:
				Upscaling::NotifyWindowFocus(a_wParam != FALSE);
				break;
			case WM_ACTIVATE:
				Upscaling::NotifyWindowFocus(LOWORD(a_wParam) != WA_INACTIVE);
				break;
			case WM_SETFOCUS:
				Upscaling::NotifyWindowFocus(true);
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
			const bool temporal = Util::GetTemporal();
			globals::state->UpdateSharedData(false, false);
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
							globals::d3d::context->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(vertexShader->shader), NULL, NULL);
							state->customVertexShader = vertexShader;
							*globals::game::currentVertexShader = a_vertexShader;
							globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_VERTEX_DESC);
							return;
						}
					}
				}
			}

			globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_VERTEX_DESC);

			state->customVertexShader = nullptr;
			*globals::game::currentVertexShader = a_vertexShader;
			globals::d3d::context->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(a_vertexShader->shader), NULL, NULL);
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
							globals::d3d::context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(pixelShader->shader), NULL, NULL);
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
				globals::d3d::context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(a_pixelShader->shader), NULL, NULL);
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

			auto camera = RE::PlayerCamera::GetSingleton();
			ret->x = camera->cameraRoot->world.translate.x;
			ret->y = camera->cameraRoot->world.translate.y;
			ret->z = camera->cameraRoot->world.translate.z;

			return ret;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

#ifdef TRACY_ENABLE
	struct Main_Update
	{
		static void thunk(RE::Main* a_this, float a2)
		{
			func(a_this, a2);
			FrameMark;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
#endif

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
				auto state = globals::state;
				auto shaderCache = globals::shaderCache;
				auto& vl = globals::features::volumetricLighting;
				bool isVLGenerate = false;

				if (shaderCache->IsEnabled() && state->ShaderEnabled(RE::BSShader::Type::ImageSpace)) {
					RE::BSImagespaceShader* isShader = CurrentlyDispatchedShader;
					uint32_t techniqueId = CurrentComputeShaderTechniqueId;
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

		// This input hook also drives per-frame Reflex update (see BSInputDeviceManager_PollInputDevices::thunk).
		logger::info("Hooking BSInputDeviceManager::PollInputDevices");
		stl::write_thunk_call<BSInputDeviceManager_PollInputDevices>(REL::RelocationID(67315, 68617).address() + REL::Relocate(0x7B, 0x7B));

		logger::info("Hooking BSShader::LoadShaders");
		stl::detour_thunk<BSShader_LoadShaders>(REL::RelocationID(101339, 108326));

		logger::info("Hooking BSShader::BeginTechnique");
		stl::detour_thunk<BSShader_BeginTechnique>(REL::RelocationID(101341, 108328));

		stl::write_thunk_call<BSShader__BeginTechnique_SetVertexShader>(REL::RelocationID(101341, 108328).address() + REL::Relocate(0xC3, 0xD5));
		stl::write_thunk_call<BSShader__BeginTechnique_SetPixelShader>(REL::RelocationID(101341, 108328).address() + REL::Relocate(0xD7, 0xEB));

		logger::info("Hooking BSGraphics::SetDirtyStates");
		stl::detour_thunk<BSGraphics_SetDirtyStates>(REL::RelocationID(75580, 77386));

		// CS_NO_PASS_PREFETCH=1: A/B escape hatch to run without the next-pass prefetch detour.
		char noPassPrefetch[2] = {};
		if (!(GetEnvironmentVariableA("CS_NO_PASS_PREFETCH", noPassPrefetch, sizeof(noPassPrefetch)) && noPassPrefetch[0] == '1')) {
			logger::info("Hooking BSBatchRenderer::RenderPassImmediately (next-pass prefetch)");
			stl::detour_thunk<BSBatchRenderer_RenderPassImmediately1>(REL::RelocationID(100854, 107644));
		} else {
			logger::info("BSBatchRenderer::RenderPassImmediately prefetch disabled via CS_NO_PASS_PREFETCH");
		}

		InstallRenderPassHooks();

		logger::info("Hooking BSGraphics::Renderer::InitD3D");
		stl::write_thunk_call<BSGraphics_Renderer_Init_InitD3D>(REL::RelocationID(75595, 77226).address() + REL::Relocate(0x50, 0x2BC));

		logger::info("Hooking WndProcHandler");
		stl::write_thunk_call<RegisterClassA_Hook, 6>(REL::VariantID(75591, 77226, 0xDC4B90).address() + REL::VariantOffset(0x8E, 0x15C, 0x99).offset());

		logger::info("Hooking BSShaderRenderTargets::Create");
		stl::detour_thunk<BSShaderRenderTargets_Create>(REL::RelocationID(100458, 107175));

		logger::info("Hooking BSShaderRenderTargets::Create::CreateRenderTarget(s)");
		stl::write_thunk_call<CreateRenderTarget_Main>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x3F0, 0x3F3));
		stl::write_thunk_call<CreateRenderTarget_Snow>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x406, 0x409));
		stl::write_thunk_call<CreateRenderTarget_SnowSwap>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x41C, 0x41F));
		stl::write_thunk_call<CreateRenderTarget_Normals>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x458, 0x45B));
		stl::write_thunk_call<CreateRenderTarget_NormalsSwap>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x46B, 0x46E));
		stl::write_thunk_call<CreateRenderTarget_MotionVectors>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x4F0, 0x4EF));

		stl::write_thunk_call<CreateRenderTarget_RefractionNormals>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x503, 0x502));
		stl::write_thunk_call<CreateRenderTarget_UnderwaterMask>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xB19, 0xB19));

		stl::write_thunk_call<CreateDepthStencil_PrecipitationMask>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x1245, 0x123B));
		stl::write_thunk_call<CreateCubemapRenderTarget_Reflections>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xA25, 0xA25));
		stl::write_thunk_call<CreateDepthStencil_Reflections>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xA59, 0xA59));

#ifdef TRACY_ENABLE
		stl::write_thunk_call<Main_Update>(REL::RelocationID(35551, 36544).address() + REL::Relocate(0x11F, 0x160));
#endif

		logger::info("Hooking BSImagespaceShader");
		stl::detour_thunk<CSShadersSupport::BSImagespaceShader_DispatchComputeShader>(REL::RelocationID(100952, 107734));
		stl::write_vfunc<0x1, WaterBlendHistory::BSImagespaceShader_Render>(RE::VTABLE_BSImagespaceShaderISWaterBlend[3]);

		LegacyGraphicsCompatibility::Install();

		logger::info("Hooking BSComputeShader");
		stl::write_vfunc<0x02, CSShadersSupport::BSComputeShader_Dispatch>(RE::VTABLE_BSComputeShader[0]);

		logger::info("Hooking Renderer::DispatchCSShader");
		stl::detour_thunk<CSShadersSupport::Renderer_DispatchCSShader>(REL::RelocationID(75532, 77329));

		logger::info("Hooking TESWaterReflections::Update_Actor::GetLOSPosition for Sky Reflection Fix");
		stl::write_thunk_call<TESWaterReflections_Update_Actor_GetLOSPosition>(REL::RelocationID(31373, 32160).address() + REL::Relocate(0x1AD, 0x1CA));

		logger::info("Hooking weather extensions");
		stl::detour_thunk<WeatherExtensions::Precipitation_Restore>(REL::RelocationID(25640, 26181));
		stl::detour_thunk<WeatherExtensions::Sky_UpdateColors>(REL::RelocationID(25686, 26233));
		stl::detour_thunk<WeatherExtensions::Sky_UpdateWeather>(REL::RelocationID(25684, 26231));
		stl::detour_thunk<WeatherExtensions::Sky_SetDirectionalAmbientColors>(REL::RelocationID(98989, 105643));

		logger::info("Hooking MenuManager::DrawInterfaceStart for menu TAA");
		stl::detour_thunk<MenuManagerDrawInterfaceStart>(REL::RelocationID(79947, 82084));

		logger::info("Installing SetupGeometry hooks");
		stl::write_vfunc<0x6, LightingExtensions::BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		stl::write_vfunc<0x6, EffectExtensions::BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
		stl::write_vfunc<0x6, SkyExtensions::BSSkyShader_SetupGeometry>(RE::VTABLE_BSSkyShader[0]);
		stl::write_thunk_call<GrassExtensions::BSGrassShaderProperty_ctor>(REL::RelocationID(15214, 15383).address() + Util::VersionedRelocation::Select(0x45B, 0x4F5, 0x4FD));
		stl::write_vfunc<0x6, GrassExtensions::BSGrassShader_SetupGeometry>(RE::VTABLE_BSGrassShader[0]);
		stl::write_vfunc<0x6, PostProcessingExtensions::BSParticleShader_SetupGeometry>(RE::VTABLE_BSParticleShader[0]);
		stl::write_vfunc<0x7, PostProcessingExtensions::BSParticleShader_RestoreGeometry>(RE::VTABLE_BSParticleShader[0]);

		logger::info("Installing post-processing hooks");
		stl::write_thunk_call<PostProcessingExtensions::Main_HDRTonemapBlendCinematic_Render>(REL::RelocationID(99023, 105674).address() + REL::Relocate(0x1EA, 0x178));
		if (REL::Module::IsSE())
			stl::write_thunk_call<PostProcessingExtensions::Main_HDRTonemapBlendCinematic_Render>(REL::RelocationID(99023, 105674).address() + REL::Relocate(0x230, 0x178));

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
	}

	void InstallEarlyHooks()
	{
		// Aftermath installs itself into the driver at device creation, so it has to be armed
		// before DXVK brings a Vulkan device up. Arming it later collects nothing, silently.
		Aftermath::Enable();

		// Load DXVK before the game creates its D3D11 device.
		const bool nativeMode = DxvkLoader::NativeModeRequested();
		const bool dxvkLoaded = DxvkLoader::Load();
		if (!nativeMode && !dxvkLoaded) {
			stl::report_and_fail(
				"Community Shaders could not load its bundled DXVK renderer (dxvk_d3d11.dll / dxvk_dxgi.dll) "
				"from Data/SKSE/Plugins/CommunityShaders/bin. Reinstall Community Shaders or verify the files exist."sv);
		}
		if (nativeMode) {
			globals::features::upscaling.loaded = false;
			logger::info("[Native] CS_NATIVE_D3D11=1: DXVK + upscaling disabled, using system d3d11/dxgi");
		}

		if (!globals::features::upscaling.loaded) {
			logger::info("Hooking D3D11CreateDeviceAndSwapChain");
			const auto iatOriginal = SKSE::PatchIAT(hk_D3D11CreateDeviceAndSwapChain, "d3d11.dll", "D3D11CreateDeviceAndSwapChain");
			*(uintptr_t*)&ptrD3D11CreateDeviceAndSwapChain = dxvkLoaded ?
			                                                     reinterpret_cast<uintptr_t>(DxvkLoader::GetD3D11CreateDeviceAndSwapChain()) :
			                                                     iatOriginal;
		}

		logger::info("Hooking CreateDXGIFactory");
		const auto dxgiOriginal = SKSE::PatchIAT(hk_CreateDXGIFactory, "dxgi.dll", "CreateDXGIFactory");
		*(uintptr_t*)&ptrCreateDXGIFactory = dxvkLoaded ?
		                                         reinterpret_cast<uintptr_t>(DxvkLoader::GetCreateDXGIFactory()) :
		                                         dxgiOriginal;
	}
}
