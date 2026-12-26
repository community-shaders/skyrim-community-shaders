#include "OrderIndependentTransparency.h"
#include "../I18n/I18n.h"
#include "Deferred.h"
#include "Features/HDRDisplay.h"
#include "Features/RenderDoc.h"
#include "Features/TerrainBlending.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Upscaling.h"
#include <RE/T/TESWaterSystem.h>

#define I18N_KEY_PREFIX "feature.oit."

namespace
{
	constexpr uint OITCaptureMultiplicativeFlag = 1U << 0;
	constexpr uint OITEnabledFlag = 1U << 1;

	// Minimal ABI-compatible AMD AGS v6.x declarations (MIT License, GPUOpen AGS_SDK v6.3.1)
	struct AGSContext;
	struct AGSConfiguration;
	struct AGSGPUInfo;

	enum AGSReturnCode : int
	{
		AGS_SUCCESS = 0,
	};

	enum AGSCrossfireMode : int
	{
		AGS_CROSSFIRE_MODE_DRIVER_AFR = 0,
		AGS_CROSSFIRE_MODE_EXPLICIT_AFR = 1,
		AGS_CROSSFIRE_MODE_DISABLE = 2
	};

	struct AGSDX11DeviceCreationParams
	{
		IDXGIAdapter* pAdapter;
		D3D_DRIVER_TYPE DriverType;
		HMODULE Software;
		UINT Flags;
		const D3D_FEATURE_LEVEL* pFeatureLevels;
		UINT FeatureLevels;
		UINT SDKVersion;
		const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc;
	};

	struct AGSDX11ExtensionParams
	{
		const WCHAR* pAppName;
		const WCHAR* pEngineName;
		unsigned int appVersion;
		unsigned int engineVersion;
		unsigned int numBreadcrumbMarkers;
		unsigned int uavSlot;
		AGSCrossfireMode crossfireMode;
	};

	struct AGSDX11ExtensionsSupported
	{
		unsigned int quadList: 1;
		unsigned int screenRectList: 1;
		unsigned int uavOverlap: 1;
		unsigned int depthBoundsTest: 1;
		unsigned int multiDrawIndirect: 1;
		unsigned int multiDrawIndirectCountIndirect: 1;
		unsigned int crossfireAPI: 1;
		unsigned int createShaderControls: 1;
		unsigned int intrinsics16: 1;
		unsigned int multiView: 1;
		unsigned int intrinsics17: 1;
		unsigned int appRegistration: 1;
		unsigned int breadcrumbMarkers: 1;
		unsigned int MDIDeferredContexts: 1;
		unsigned int UAVOverlapDeferredContexts: 1;
		unsigned int depthBoundsDeferredContexts: 1;
		unsigned int intrinsics19: 1;
		unsigned int getWaveSize: 1;
		unsigned int baseVertex: 1;
		unsigned int baseInstance: 1;
		unsigned int padding: 12;
	};
	static_assert(sizeof(AGSDX11ExtensionsSupported) == sizeof(unsigned int));

	struct AGSDX11ReturnedParams
	{
		ID3D11Device* pDevice;
		ID3D11DeviceContext* pImmediateContext;
		IDXGISwapChain* pSwapChain;
		D3D_FEATURE_LEVEL featureLevel;
		AGSDX11ExtensionsSupported extensionsSupported;
		unsigned int crossfireGPUCount;
		void* breadcrumbBuffer;
	};

	using PFN_agsGetVersionNumber = int (*)();
	using PFN_agsInitialize = AGSReturnCode (*)(int, const AGSConfiguration*, AGSContext**, AGSGPUInfo*);
	using PFN_agsDeInitialize = AGSReturnCode (*)(AGSContext*);
	using PFN_agsDriverExtensionsDX11_CreateDevice = AGSReturnCode (*)(AGSContext*, const AGSDX11DeviceCreationParams*, const AGSDX11ExtensionParams*, AGSDX11ReturnedParams*);
	using PFN_agsDriverExtensionsDX11_BeginUAVOverlap = AGSReturnCode (*)(AGSContext*, ID3D11DeviceContext*);
	using PFN_agsDriverExtensionsDX11_EndUAVOverlap = AGSReturnCode (*)(AGSContext*, ID3D11DeviceContext*);

	using PFN_nvapi_QueryInterface = void* (*)(uint32_t);
	using PFN_NvAPI_Initialize = int (*)();
	using PFN_NvAPI_D3D11_BeginUAVOverlap = int (*)(IUnknown*);
	using PFN_NvAPI_D3D11_EndUAVOverlap = int (*)(IUnknown*);

	struct UavOverlapState
	{
		HMODULE agsModule = nullptr;
		AGSContext* agsContext = nullptr;
		PFN_agsDriverExtensionsDX11_BeginUAVOverlap agsBegin = nullptr;
		PFN_agsDriverExtensionsDX11_EndUAVOverlap agsEnd = nullptr;
		bool agsSupported = false;

		HMODULE nvapiModule = nullptr;
		PFN_NvAPI_D3D11_BeginUAVOverlap nvBegin = nullptr;
		PFN_NvAPI_D3D11_EndUAVOverlap nvEnd = nullptr;
		bool nvSupported = false;
	} g_uavOverlap;
}

NLOHMANN_JSON_SERIALIZE_ENUM(OrderIndependentTransparency::Method,
	{ { OrderIndependentTransparency::Method::OIT_DISABLED, "Disabled" },
		{ OrderIndependentTransparency::Method::OIT_VISUALIZE, "Visualize" },
		{ OrderIndependentTransparency::Method::OIT_AT, "AT" },
		{ OrderIndependentTransparency::Method::OIT_BLENDED, "Blended" },
		{ OrderIndependentTransparency::Method::OIT_RVO, "RVO" } })

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(OrderIndependentTransparency::Settings,
	Method,
	BufferSize,
	MaxLayers,
	AlphaThreshold,
	DepthThreshold,
	DistanceThreshold,
	CaptureMultiplicativeLayer,
	OverrideRenderTargets,
	WriteDepth,
	WriteDepthThreshold,
	WBOITAdditiveAlphaScale,
	WBOITMinProjectedDistance,
	WBOITWeightMin,
	WBOITWeightMax,
	SSRAlphaScale)

std::span<const D3D_SHADER_MACRO> OrderIndependentTransparency::GetShaderDefines() const
{
	return { &shaderDefines[0], 1UZ + (settings.Method == Method::OIT_RVO) };
}

static constexpr const char OIT_METHOD_DEFINES[][2] = { "0", "1", "1", "3", "2" };

bool OrderIndependentTransparency::UpdateShaderDefines()
{
	D3D_SHADER_MACRO defines[2] = { 0 };
	defines[0].Name = "OIT";
	defines[0].Definition = OIT_METHOD_DEFINES[(int)settings.Method];
	std::array<char, 4> definesBuffer;
	definesBuffer.fill(0);
	if (settings.Method == Method::OIT_RVO) {
		defines[1].Name = "OIT_NODE_COUNT";
		defines[1].Definition = definesBuffer.data();

		// convert MaxLayers to string in shaderDefineBuffer
		for (char& c : definesBuffer) c = 0;
		std::to_chars(definesBuffer.data(), definesBuffer.data() + definesBuffer.size(), GetNodeCount());
	} else {
		defines[1] = shaderDefines[1];  // keep the previous value, so we can detect change
	}

	auto SV = [](const char* str) { return str ? std::string_view(str) : std::string_view{}; };

	if (SV(shaderDefines[0].Definition) != SV(defines[0].Definition) || SV(shaderDefines[1].Definition) != SV(defines[1].Definition)) {
		shaderDefineBuffer = definesBuffer;
		if (defines[1].Definition == definesBuffer.data())
			defines[1].Definition = shaderDefineBuffer.data();
		shaderDefines[0] = defines[0];
		shaderDefines[1] = defines[1];

		auto new_defines = GetShaderDefines();
		auto define_str = new_defines | std::views::transform([](const D3D_SHADER_MACRO& def) {
			if (def.Name && def.Definition)
				return std::string(def.Name) + "=" + std::string(def.Definition) + " ";
			else if (def.Name)
				return std::string(def.Name);
			else
				return std::string{};
		}) | std::views::join_with(',') |
		                  std::ranges::to<std::string>();
		logger::info("[OIT] Shader defines updated [{}]: {}", new_defines.size(), define_str);
		return true;
	} else {
		logger::info("[OIT] Shader defines unchanged: OIT={}->{} OIT_NODE_COUNT={}->{}", SV(shaderDefines[0].Definition), SV(defines[0].Definition), SV(shaderDefines[1].Definition), SV(defines[1].Definition));
	}
	return false;
}

bool OrderIndependentTransparency::HasShaderDefine(RE::BSShader::Type /*shaderType*/)
{
	return false;
}

struct Main_RenderWorld_RenderTransparency
{
	static void thunk(RE::BSShaderAccumulator* accumulator, uint32_t renderFlags);
	static inline REL::Relocation<decltype(thunk)> func;
};

template <RE::BSShader::Type ShaderType>
struct BSShader_SetupGeometry
{
	static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
	{
		globals::features::orderIndependentTransparency.SetupGeometry(shader, pass, renderFlags);
		func(shader, pass, renderFlags);
	}

	static inline REL::Relocation<decltype(thunk)> func;
};

template <RE::BSShader::Type ShaderType>
struct BSShader_RestoreGeometry
{
	static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
	{
		func(shader, pass, renderFlags);
		globals::features::orderIndependentTransparency.RestoreGeometry(shader, pass, renderFlags);
	}

	static inline REL::Relocation<decltype(thunk)> func;
};

struct Renderer_Flush_OMSetRenderTargets
{
	static void thunk(ID3D11DeviceContext* a_self, UINT a_numViews, ID3D11RenderTargetView** a_ppRenderTargetViews, ID3D11DepthStencilView* a_depthStencilView)
	{
		auto& oit = globals::features::orderIndependentTransparency;
		if (!oit.inAlphaPass)
			a_self->OMSetRenderTargets(a_numViews, a_ppRenderTargetViews, a_depthStencilView);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct Renderer_Flush
{
	static void thunk(RE::BSGraphics::Renderer* renderer, uint8_t flags)
	{
		// Prevent render target change during the alpha pass
		// Effect shader forced RT change in sub_1414EA1B0 + 0x43
		// And called renderer flush in sub_1414EA1B0 + 0x5E
		// So we have to hook in this level
		auto& oit = globals::features::orderIndependentTransparency;
		oit.PreSetStateDirty();
		func(renderer, flags);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

template <RE::BSShader::Type ShaderType>
constexpr REL::VariantID VTABLE_BSShader;
template <>
constexpr REL::VariantID VTABLE_BSShader<RE::BSShader::Type::Lighting> = RE::VTABLE_BSLightingShader[0];
template <>
constexpr REL::VariantID VTABLE_BSShader<RE::BSShader::Type::Effect> = RE::VTABLE_BSEffectShader[0];
template <>
constexpr REL::VariantID VTABLE_BSShader<RE::BSShader::Type::Particle> = RE::VTABLE_BSParticleShader[0];
template <RE::BSShader::Type ShaderType>
void HookSetupGeometry()
{
	stl::write_vfunc<0x6, BSShader_SetupGeometry<ShaderType>>(VTABLE_BSShader<ShaderType>);
	stl::write_vfunc<0x7, BSShader_RestoreGeometry<ShaderType>>(VTABLE_BSShader<ShaderType>);
}

void OrderIndependentTransparency::PostPostLoad()
{
	logger::info("[OIT] Hooking BSShader_SetupGeometry");
	HookSetupGeometry<RE::BSShader::Type::Lighting>();
	HookSetupGeometry<RE::BSShader::Type::Effect>();
	HookSetupGeometry<RE::BSShader::Type::Particle>();

	logger::info("[OIT] Hooking Main_RenderWorld_RenderTransparency");
	stl::detour_thunk<Main_RenderWorld_RenderTransparency>(REL::RelocationID(99940, 106585));

	logger::info("[OIT] Hooking Renderer_Flush");
	// Need RE for SSE/VR
	if (REL::Module::IsAE()) {
		stl::detour_thunk<Renderer_Flush>(REL::RelocationID(77247, 77247));
	}
}

void OrderIndependentTransparency::DataLoaded()
{
	UpdateShaderDefines();
}

void OrderIndependentTransparency::DrawSettings()
{
	struct DirtyFlags
	{
		bool PixelBuffer = false;
		bool ConstantBuffer = false;
		bool CompositionShader = false;
		bool ShaderDefines = false;

		~DirtyFlags()
		{
			auto& oit = globals::features::orderIndependentTransparency;
			if (ConstantBuffer) {
				oit.UpdateShaderConstantBuffer();
			}
			if (ShaderDefines) {
				if (oit.UpdateShaderDefines()) {
					logger::info("[OIT] Shader defines changed, clearing shader cache.");
					globals::shaderCache->Clear();
					if (oit.settings.Method == Method::OIT_RVO && !oit.colorBuffer.has_value()) {
						PixelBuffer = true;
					}
				}
			}
			if (PixelBuffer || ShaderDefines) {
				oit.SetupPixelBuffers();
			}
			if (CompositionShader) {
				oit.ClearShaderCache();
			} else if (ShaderDefines) {
				oit.CompileShaders();
			}
		}
	} dirtied;

	struct EnableScope
	{
		bool Disabled;
		EnableScope(bool EnableCondition) : Disabled(!EnableCondition)
		{
			if (Disabled)
				ImGui::BeginDisabled();
		}
		~EnableScope()
		{
			if (Disabled)
				ImGui::EndDisabled();
		}
	};

	if (ImGui::TreeNodeEx(T(TKEY("method"), "Method"), ImGuiTreeNodeFlags_DefaultOpen)) {
		bool methodChanged = false;
		methodChanged |= ImGui::RadioButton(T(TKEY("method_disabled"), "Disabled"), (int*)&settings.Method, Method::OIT_DISABLED);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("method_disabled_tooltip"), "Disable OIT without unloading the feature."));
		}
		methodChanged |= ImGui::RadioButton(T(TKEY("method_visualize"), "Visualize (Performance Tuning)"), (int*)&settings.Method, Method::OIT_VISUALIZE);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("method_visualize_tooltip"),
								  "Visualizes the number of transparent layers blended per pixel.\n"
								  "Use this to tune performance settings.\n"
								  "Layer counts progress from blue through cyan, green, yellow, orange, red, purple, and white."));
		}
		methodChanged |= ImGui::RadioButton(T(TKEY("method_blended"), "Fast Approximation (Fog, Hair, Grass, ...)"), (int*)&settings.Method, Method::OIT_BLENDED);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("method_blended_tooltip"),
								  "Uses weighted, blended OIT.\n"
								  "Fast, but approximate: dense or highly opaque layers can appear overbright.\n"
								  "Best for volumetric fog, hair, and grass with many overlapping layers.\n"
								  "Has a negligible to minimal performance cost."));
		}
		methodChanged |= ImGui::RadioButton(T(TKEY("method_adaptive"), "Balanced (Characters, Clothing, ...)"), (int*)&settings.Method, Method::OIT_AT);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("method_adaptive_tooltip"),
								  "Uses adaptive transparency.\n"
								  "Accurate up to the configured maximum layer count; additional layers use an error approximation.\n"
								  "Fast, but may flicker or show artifacts beyond the layer limit.\n"
								  "Typically uses about 10% more GPU time and is memory-bound."));
		}
		methodChanged |= ImGui::RadioButton(T(TKEY("method_stable"), "Stable (Slow)"), (int*)&settings.Method, Method::OIT_RVO);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("method_stable_tooltip"),
								  "Uses MLAB (Multi-Layer Alpha Blend), Intel's Adaptive Order-Independent Transparency (AOIT); requires DirectX 11.3 or newer.\n"
								  "Unreal Engine's default OIT method for its predictability.\n"
								  "Uses Rasterizer Ordered Views to avoid flickering with bounded memory.\n"
								  "Has a major performance cost compared with the other methods.\n"
								  "Very expensive when Max Layers is greater than 4."));
		}
		dirtied.ShaderDefines |= methodChanged;
		dirtied.ConstantBuffer |= methodChanged;
		ImGui::TreePop();
	}
	ImGui::Spacing();
	if (settings.Method == Method::OIT_BLENDED && ImGui::TreeNodeEx(T(TKEY("wboit_parameters"), "Tuning"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::TextWrapped("%s", T(TKEY("wboit_advanced_tuning"), "For advanced tuning, edit WBOITWeight.hlsli directly."));
		dirtied.ConstantBuffer |= ImGui::SliderFloat(T(TKEY("wboit_additive_alpha_scale"), "Additive Alpha Scale"), &settings.WBOITAdditiveAlphaScale, 0.f, 1.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wboit_additive_alpha_scale_tooltip"), "Adjust this when additive Lighting or Particle effects have sharp visible boundaries."));
		}
		dirtied.ConstantBuffer |= ImGui::SliderFloat(T(TKEY("wboit_min_projected_distance"), "Minimum Projected Distance"), &settings.WBOITMinProjectedDistance, 0.f, 1.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wboit_min_projected_distance_tooltip"), "Increase this when rain or snow particles appear overbright."));
		}
		dirtied.ConstantBuffer |= ImGui::SliderFloat(T(TKEY("wboit_min_final_weight"), "Minimum Final Weight"), &settings.WBOITWeightMin, 0.f, settings.WBOITWeightMax, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wboit_final_weight_tooltip"),
								  "Controls the final WBOIT weight range.\n"
								  "A wider range improves close-layer accuracy, favoring clothing.\n"
								  "A narrower range reduces overbright distant layers, favoring fog."));
		}
		dirtied.ConstantBuffer |= ImGui::SliderFloat(T(TKEY("wboit_max_final_weight"), "Maximum Final Weight"), &settings.WBOITWeightMax, settings.WBOITWeightMin, 10.f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wboit_final_weight_tooltip"),
								  "Controls the final WBOIT weight range.\n"
								  "A wider range improves close-layer accuracy, favoring clothing.\n"
								  "A narrower range reduces overbright distant layers, favoring fog."));
		}
		ImGui::TreePop();
	}
	ImGui::Spacing();
	if (ImGui::TreeNodeEx(T(TKEY("compatibility"), "Compatibility"), ImGuiTreeNodeFlags_DefaultOpen)) {
		dirtied.ConstantBuffer |= ImGui::Checkbox(T(TKEY("multiplicative_blend_support"), "Multiplicative Blend Support"), &settings.CaptureMultiplicativeLayer);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("multiplicative_blend_support_tooltip"),
								  "Captures grayscale multiplicative blend layers in OIT.\n"
								  "Colored multiplicative blend layers are not supported."));
		}
		ImGui::Checkbox(T(TKEY("enforce_render_target"), "Enforce Render Targets"), &settings.OverrideRenderTargets);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enforce_render_target_tooltip"),
								  "Forces transparent render targets on every draw call.\n"
								  "Has a CPU cost; enable only if transparent meshes disappear.\n"
								  "Currently affects AE only."));
		}
		dirtied.CompositionShader |= ImGui::Checkbox(T(TKEY("write_depth"), "Write Depth"), &settings.WriteDepth);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("write_depth_tooltip"),
								  "Allows OIT composition to write depth for meshes with the Write Depth flag.\n"
								  "Requires pixel shader resolve.\n"
								  "Applies to all Lighting shader materials, excluding Effect shaders."));
		}
		dirtied.ConstantBuffer |= ImGui::SliderFloat(T(TKEY("ssr_alpha_scale"), "SSR Alpha Scale"), &settings.SSRAlphaScale, 0.f, 1.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("ssr_alpha_scale_tooltip"),
								  "Scales the alpha value used for screen space reflections (SSR).\n"
								  "Adjusting this can affect the visibility and intensity of reflections.\n"
								  "Use Ctrl+Click to input value beyond 1.0\n"));
		}
		ImGui::TreePop();
	}
	ImGui::Spacing();
	if (ImGui::TreeNodeEx(T(TKEY("performance"), "Performance"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Text(T(TKEY("pass_time"), "Pass Time      = %6.2f ms"), passTime);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("pass_time_tooltip"), "CPU time spent in the engine's transparent pass."));
		}
		ImGui::Text(T(TKEY("composite_time"), "Composite Time = %6.2f ms"), compositeTime);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("composite_time_tooltip"), "CPU time spent issuing the OIT composition draw."));
		}
		{
			EnableScope _(settings.Method == Method::OIT_AT);
			dirtied.PixelBuffer |= ImGui::SliderInt(T(TKEY("pixel_buffer_size"), "Pixel Buffer Size"), (int*)&settings.BufferSize, 2, 16);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("pixel_buffer_size_tooltip"),
									  "Multiplier of the back-buffer size reserved for transparent layers.\n"
									  "Buffer overflow can cause flickering.\n"
									  "Adjust for your system's available performance and memory."));
			}
		}
		{
			EnableScope _(settings.Method == Method::OIT_AT || settings.Method == Method::OIT_RVO);
			int MaxLayers = settings.MaxLayers;
			ImGui::SliderInt(T(TKEY("max_layers"), "Maximum Layers"), &MaxLayers, 4, 32, "%d", ImGuiSliderFlags_AlwaysClamp);
			MaxLayers = ((MaxLayers + 2) / 4) * 4;  // Round to multiple of 4
			if (MaxLayers != (int)settings.MaxLayers) {
				settings.MaxLayers = MaxLayers;
				dirtied.ShaderDefines = true;
				dirtied.CompositionShader = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("max_layers_tooltip"),
									  "Maximum number of layers blended during OIT composition.\n"
									  "Layers beyond this limit can introduce artifacts.\n"
									  "Increasing this value can reduce performance."));
			}
		}
		dirtied.ConstantBuffer |= ImGui::SliderFloat(T(TKEY("alpha_cutoff"), "Alpha Cutoff"), &settings.AlphaThreshold, 0.0f, 0.1f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("alpha_cutoff_tooltip"),
								  "Pixels below this alpha value are discarded.\n"
								  "Increasing it can slightly improve performance but may introduce visible artifacts.\n"
								  "For example, values above 0.01 can fade rain particles."));
		}
		dirtied.ConstantBuffer |= ImGui::SliderFloat(T(TKEY("depth_cutoff"), "Depth Cutoff"), &settings.DepthThreshold, 0.9f, 1.0f, "%.4f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("depth_cutoff_tooltip"),
								  "Screen-space depth threshold used to avoid z-fighting from 32-bit floating-point precision limits.\n"
								  "Decrease it if overlapping transparent surfaces z-fight.\n"
								  "Values that are too low can make surfaces disappear."));
		}
		{
			EnableScope _{ settings.Method != Method::OIT_BLENDED };
			ImGui::SliderFloat(T(TKEY("distance_threshold"), "Distance Threshold"), &settings.DistanceThreshold, 0.f, Settings::InfDistanceThreshold, "%.0f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("distance_threshold_tooltip"),
									  "Starts capturing OIT at this camera distance to exclude distant, complex volumetric fog.\n"
									  "Decrease it if distant fog reduces performance or flickers.\n"
									  "Use Visualize mode to tune the threshold.\n"
									  "1 unit = 1.428 cm or 0.5625 in."));
			}
		}
		ImGui::TreePop();
	}
}

#undef I18N_KEY_PREFIX

void OrderIndependentTransparency::UpdateShaderConstantBuffer()
{
	featureCB.AlphaThreshold = settings.AlphaThreshold;
	featureCB.DepthThreshold = settings.DepthThreshold;
	featureCB.Flags = (settings.CaptureMultiplicativeLayer ? OITCaptureMultiplicativeFlag : 0) |
	                  ((loaded && settings.Method != Method::OIT_DISABLED) ? OITEnabledFlag : 0);
	featureCB.WBOITAdditiveAlphaScale = settings.WBOITAdditiveAlphaScale;
	featureCB.WBOITMinProjectedDistance = settings.WBOITMinProjectedDistance;
	featureCB.WBOITWeightMin = settings.WBOITWeightMin;
	featureCB.WBOITWeightMax = settings.WBOITWeightMax;
	featureCB.SSRAlphaScale = settings.SSRAlphaScale;
}

void OrderIndependentTransparency::OnSettingLoaded()
{
	UpdateShaderConstantBuffer();
}

void OrderIndependentTransparency::LoadSettings(json& o_json)
{
	settings = o_json;
	OnSettingLoaded();
}

void OrderIndependentTransparency::SaveSettings(json& o_json)
{
	o_json = settings;
}

void OrderIndependentTransparency::RestoreDefaultSettings()
{
	settings = {};
	OnSettingLoaded();
	if (UpdateShaderDefines()) {
		logger::info("[OIT] Shader defines changed, clearing shader cache.");
		globals::shaderCache->Clear();
	}
	SetupPixelBuffers();
	ClearShaderCache();
}

void SetupRenderTarget(RE::RENDER_TARGET target, D3D11_TEXTURE2D_DESC texDesc, D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc, D3D11_RENDER_TARGET_VIEW_DESC rtvDesc, D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc, DXGI_FORMAT format, uint bindFlags, const char* name);

// Create texture with both SRV and RTV
static void CreateTextureSR(std::optional<Texture2D>& texture, std::string_view name, const D3D11_TEXTURE2D_DESC& baseDesc, DXGI_FORMAT format)
{
	auto texDesc = baseDesc;
	texDesc.Format = format;
	texDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

	texture.emplace(texDesc);
	texture->resource->SetPrivateData(WKPDID_D3DDebugObjectName, (UINT)name.size(), name.data());
	texture->CreateSRV(CD3D11_SHADER_RESOURCE_VIEW_DESC(D3D11_SRV_DIMENSION_TEXTURE2D, format));
	texture->CreateRTV(CD3D11_RENDER_TARGET_VIEW_DESC(D3D11_RTV_DIMENSION_TEXTURE2D, format));
}

bool OrderIndependentTransparency::EnsureEngineTargets()
{
	if (engineTargetsInitialized)
		return true;

	auto* renderer = globals::game::renderer;
	auto* device = globals::d3d::device;
	auto& mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC mainDesc{};
	REX::W32::AsReal(mainTex.texture)->GetDesc(&mainDesc);
	{
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};

		REX::W32::AsReal(mainTex.SRV)->GetDesc(&srvDesc);
		REX::W32::AsReal(mainTex.RTV)->GetDesc(&rtvDesc);
		REX::W32::AsReal(mainTex.UAV)->GetDesc(&uavDesc);

		SetupRenderTarget(RE::RENDER_TARGETS::kMAIN_ONLY_ALPHA, mainDesc, srvDesc, rtvDesc, uavDesc, mainDesc.Format, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "OIT MainOnlyAlpha");
	}

	{
		auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto& postWaterCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_WATER_COPY];

		try {
			D3D11_TEXTURE2D_DESC texDesc;
			REX::W32::AsReal(mainDepth.texture)->GetDesc(&texDesc);
			DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, NULL, REX::W32::AsReal(&postWaterCopy.texture)));

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
			REX::W32::AsReal(mainDepth.depthSRV)->GetDesc(&srvDesc);
			DX::ThrowIfFailed(device->CreateShaderResourceView(REX::W32::AsReal(postWaterCopy.texture), &srvDesc, REX::W32::AsReal(&postWaterCopy.depthSRV)));

			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc;
			REX::W32::AsReal(mainDepth.views[0])->GetDesc(&dsvDesc);
			ID3D11DepthStencilView* postWaterDsv = nullptr;
			DX::ThrowIfFailed(device->CreateDepthStencilView(REX::W32::AsReal(postWaterCopy.texture), &dsvDesc, &postWaterDsv));
			postWaterCopy.views[0] = REX::W32::AsW32(postWaterDsv);
		} catch (const DX::com_exception& e) {
			logger::error("Failed to create post-water depth copy: {}", e.what());
			DisableForResourceFailure();
			return false;
		}
	}

	engineTargetsInitialized = true;
	return true;
}

void OrderIndependentTransparency::SetupResources()
{
	auto disable = [this] { DisableForResourceFailure(); };
	auto* device = globals::d3d::device;

	logger::info("[OIT] Setting up Order Independent Transparency resources...");

	{
		D3D11_DEPTH_STENCIL_DESC depthStencilDesc{};
		depthStencilDesc.DepthEnable = true;
		depthStencilDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depthStencilDesc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		depthStencilDesc.StencilEnable = false;
		try {
			DX::ThrowIfFailed(device->CreateDepthStencilState(&depthStencilDesc, depthStencilState.put()));
		} catch (const DX::com_exception& e) {
			logger::error("Failed to create depth stencil state {}", e.what());
			disable();
			return;
		}
		depthStencilDesc.DepthEnable = true;
		depthStencilDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		depthStencilDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
		try {
			DX::ThrowIfFailed(device->CreateDepthStencilState(&depthStencilDesc, resolveDepthStencilState.put()));
		} catch (const DX::com_exception& e) {
			logger::error("Failed to create depth stencil state {}", e.what());
			disable();
			return;
		}

		D3D11_BLEND_DESC wboitBlendDesc{};
		wboitBlendDesc.AlphaToCoverageEnable = false;
		wboitBlendDesc.IndependentBlendEnable = true;
		for (auto slot : { 3, 4 }) {
			auto& rt = wboitBlendDesc.RenderTarget[slot];
			rt.BlendEnable = true;
			rt.SrcBlend = D3D11_BLEND_ONE;
			rt.DestBlend = D3D11_BLEND_ONE;
			rt.BlendOp = D3D11_BLEND_OP_ADD;
			rt.SrcBlendAlpha = D3D11_BLEND_ONE;
			rt.DestBlendAlpha = D3D11_BLEND_ONE;
			rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		}
		{
			auto& rt = wboitBlendDesc.RenderTarget[5];
			rt.BlendEnable = true;
			rt.SrcBlend = D3D11_BLEND_ZERO;
			rt.DestBlend = D3D11_BLEND_SRC_COLOR;
			rt.BlendOp = D3D11_BLEND_OP_ADD;
			rt.SrcBlendAlpha = D3D11_BLEND_ONE;
			rt.DestBlendAlpha = D3D11_BLEND_ONE;
			rt.BlendOpAlpha = D3D11_BLEND_OP_MIN;
			rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_ALPHA;
		}
		try {
			DX::ThrowIfFailed(device->CreateBlendState(&wboitBlendDesc, wboitBlendState.put()));
		} catch (const DX::com_exception& e) {
			logger::error("Failed to create weighted blended OIT blend state {}", e.what());
			disable();
			return;
		}

		D3D11_BLEND_DESC blendDesc{};
		blendDesc.AlphaToCoverageEnable = false;
		blendDesc.IndependentBlendEnable = true;
		for (auto slot : { 0, 1 }) {
			auto& rt = blendDesc.RenderTarget[slot];
			rt.BlendEnable = true;
			rt.SrcBlend = D3D11_BLEND_ONE;
			rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
			rt.BlendOp = D3D11_BLEND_OP_ADD;
			rt.SrcBlendAlpha = D3D11_BLEND_ONE;
			rt.DestBlendAlpha = D3D11_BLEND_ZERO;
			rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		}
		blendDesc.RenderTarget[2].BlendEnable = false;
		blendDesc.RenderTarget[2].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
		try {
			DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, resolveBlendState.put()));
		} catch (const DX::com_exception& e) {
			logger::error("Failed to create blend state {}", e.what());
			disable();
			return;
		}

		// 16-byte immutable zero buffer used to reset nodesBuffer[0] atomic allocator on GPU
		static constexpr FragmentListNode zeroNode{};
		D3D11_BUFFER_DESC zeroDesc{};
		zeroDesc.ByteWidth = sizeof(FragmentListNode);
		zeroDesc.Usage = D3D11_USAGE_IMMUTABLE;
		zeroDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		zeroDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		zeroDesc.StructureByteStride = sizeof(FragmentListNode);
		D3D11_SUBRESOURCE_DATA zeroInit{ &zeroNode, 0, 0 };
		try {
			DX::ThrowIfFailed(device->CreateBuffer(&zeroDesc, &zeroInit, nodeCounterZeroBuffer.put()));
			Util::SetResourceName(nodeCounterZeroBuffer.get(), "OIT::NodeCounterZeroBuffer");
		} catch (const DX::com_exception& e) {
			logger::error("Failed to create OIT counter zero buffer: {}", e.what());
			disable();
			return;
		}
	}

	if (!SetupPixelBuffers()) {
		return;
	}

	InitUAVOverlap(device);
	CompileShaders();
	logger::info("[OIT] Order Independent Transparency resources setup complete.");
}

bool OrderIndependentTransparency::TryCreateDeviceWithAGS(
	IDXGIAdapter* pAdapter,
	D3D_DRIVER_TYPE DriverType,
	HMODULE Software,
	UINT Flags,
	const D3D_FEATURE_LEVEL* pFeatureLevels,
	UINT FeatureLevels,
	UINT SDKVersion,
	const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
	IDXGISwapChain** ppSwapChain,
	ID3D11Device** ppDevice,
	D3D_FEATURE_LEVEL* pFeatureLevel,
	ID3D11DeviceContext** ppImmediateContext)
{
	if (!loaded || !pAdapter || RenderDoc::IsLoaded())
		return false;

	DXGI_ADAPTER_DESC desc{};
	if (FAILED(pAdapter->GetDesc(&desc)) || desc.VendorId != 0x1002)
		return false;

	HMODULE mod = LoadLibraryW(L"Data\\Shaders\\OIT\\amd_ags_x64.dll");
	if (!mod)
		mod = LoadLibraryW(L"Data\\SKSE\\Plugins\\CommunityShaders\\amd_ags_x64.dll");
	if (!mod) {
		logger::info("[OIT] amd_ags_x64.dll not found; AMD DX11 UAV overlap unavailable.");
		return false;
	}

	auto pGetVer = reinterpret_cast<PFN_agsGetVersionNumber>(GetProcAddress(mod, "agsGetVersionNumber"));
	auto pInit = reinterpret_cast<PFN_agsInitialize>(GetProcAddress(mod, "agsInitialize"));
	auto pDeInit = reinterpret_cast<PFN_agsDeInitialize>(GetProcAddress(mod, "agsDeInitialize"));
	auto pCreateDev = reinterpret_cast<PFN_agsDriverExtensionsDX11_CreateDevice>(GetProcAddress(mod, "agsDriverExtensionsDX11_CreateDevice"));
	auto pBegin = reinterpret_cast<PFN_agsDriverExtensionsDX11_BeginUAVOverlap>(GetProcAddress(mod, "agsDriverExtensionsDX11_BeginUAVOverlap"));
	auto pEnd = reinterpret_cast<PFN_agsDriverExtensionsDX11_EndUAVOverlap>(GetProcAddress(mod, "agsDriverExtensionsDX11_EndUAVOverlap"));

	if (!pGetVer || !pInit || !pCreateDev || !pBegin || !pEnd) {
		logger::warn("[OIT] amd_ags_x64.dll missing expected AGS v6 exports.");
		FreeLibrary(mod);
		return false;
	}

	const int ver = pGetVer();
	const int major = (ver >> 22) & 0x3FF;
	const int minor = (ver >> 12) & 0x3FF;
	const int patch = ver & 0xFFF;
	if (major != 6) {
		logger::warn("[OIT] Unsupported AGS major version {}.{}.{} (expected 6.x).", major, minor, patch);
		FreeLibrary(mod);
		return false;
	}

	AGSContext* ctx = nullptr;
	AGSReturnCode rc = pInit(ver, nullptr, &ctx, nullptr);
	if (rc != AGS_SUCCESS || !ctx) {
		logger::warn("[OIT] agsInitialize failed (rc={}).", static_cast<int>(rc));
		FreeLibrary(mod);
		return false;
	}

	AGSDX11DeviceCreationParams createParams{};
	createParams.pAdapter = pAdapter;
	createParams.DriverType = DriverType;
	createParams.Software = Software;
	createParams.Flags = Flags;
	createParams.pFeatureLevels = pFeatureLevels;
	createParams.FeatureLevels = FeatureLevels;
	createParams.SDKVersion = SDKVersion;
	createParams.pSwapChainDesc = pSwapChainDesc;

	AGSDX11ExtensionParams extParams{};
	extParams.pAppName = L"SkyrimSE";
	extParams.pEngineName = L"CommunityShaders";
	extParams.appVersion = 0xFFFFAD00;
	extParams.engineVersion = 0xFFFFAD00;
	extParams.numBreadcrumbMarkers = 0;
	extParams.uavSlot = 0;
	extParams.crossfireMode = AGS_CROSSFIRE_MODE_DRIVER_AFR;

	AGSDX11ReturnedParams retParams{};
	rc = pCreateDev(ctx, &createParams, &extParams, &retParams);
	if (rc != AGS_SUCCESS || !retParams.pDevice || !retParams.pImmediateContext || (pSwapChainDesc && !retParams.pSwapChain)) {
		logger::warn("[OIT] agsDriverExtensionsDX11_CreateDevice failed (rc={}); falling back to standard D3D11CreateDevice.", static_cast<int>(rc));
		if (pDeInit)
			pDeInit(ctx);
		FreeLibrary(mod);
		return false;
	}

	if (ppDevice)
		*ppDevice = retParams.pDevice;
	if (ppImmediateContext)
		*ppImmediateContext = retParams.pImmediateContext;
	if (pFeatureLevel)
		*pFeatureLevel = retParams.featureLevel;
	if (ppSwapChain && pSwapChainDesc)
		*ppSwapChain = retParams.pSwapChain;

	g_uavOverlap.agsModule = mod;
	g_uavOverlap.agsContext = ctx;
	g_uavOverlap.agsBegin = pBegin;
	g_uavOverlap.agsEnd = pEnd;
	g_uavOverlap.agsSupported = retParams.extensionsSupported.uavOverlap != 0;

	logger::info("[OIT] Created D3D11 device via AMD AGS v{}.{}.{} (uavOverlap={}, uavOverlapDeferred={}).",
		major, minor, patch,
		static_cast<uint32_t>(retParams.extensionsSupported.uavOverlap),
		static_cast<uint32_t>(retParams.extensionsSupported.UAVOverlapDeferredContexts));
	return true;
}

void OrderIndependentTransparency::InitUAVOverlap(ID3D11Device* device)
{
	if (g_uavOverlap.agsSupported || g_uavOverlap.nvSupported || !device || RenderDoc::IsLoaded())
		return;

	winrt::com_ptr<IDXGIDevice> dxgiDevice;
	winrt::com_ptr<IDXGIAdapter> adapter;
	if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) || FAILED(dxgiDevice->GetAdapter(adapter.put())))
		return;

	DXGI_ADAPTER_DESC desc{};
	if (FAILED(adapter->GetDesc(&desc)))
		return;

	if (desc.VendorId == 0x10DE) {
		HMODULE nv = LoadLibraryA("nvapi64.dll");
		if (!nv)
			return;
		auto query = reinterpret_cast<PFN_nvapi_QueryInterface>(GetProcAddress(nv, "nvapi_QueryInterface"));
		if (!query)
			return;
		auto nvInit = reinterpret_cast<PFN_NvAPI_Initialize>(query(0x0150E828u));
		auto nvBegin = reinterpret_cast<PFN_NvAPI_D3D11_BeginUAVOverlap>(query(0x65B93CA8u));
		auto nvEnd = reinterpret_cast<PFN_NvAPI_D3D11_EndUAVOverlap>(query(0x2216A357u));
		if (nvInit && nvBegin && nvEnd && nvInit() == 0) {
			g_uavOverlap.nvapiModule = nv;
			g_uavOverlap.nvBegin = nvBegin;
			g_uavOverlap.nvEnd = nvEnd;
			g_uavOverlap.nvSupported = true;
			logger::info("[OIT] Enabled NVIDIA NVAPI DX11 UAV overlap.");
		}
	}
}

void OrderIndependentTransparency::BeginUAVOverlap(ID3D11DeviceContext* context)
{
	if (uavOverlapActive)
		return;
	if (g_uavOverlap.agsSupported && g_uavOverlap.agsBegin && g_uavOverlap.agsContext) {
		if (g_uavOverlap.agsBegin(g_uavOverlap.agsContext, context) == AGS_SUCCESS)
			uavOverlapActive = true;
	} else if (g_uavOverlap.nvSupported && g_uavOverlap.nvBegin && context) {
		if (g_uavOverlap.nvBegin(context) == 0)
			uavOverlapActive = true;
	}
}

void OrderIndependentTransparency::EndUAVOverlap(ID3D11DeviceContext* context)
{
	if (!uavOverlapActive)
		return;
	if (g_uavOverlap.agsSupported && g_uavOverlap.agsEnd && g_uavOverlap.agsContext) {
		g_uavOverlap.agsEnd(g_uavOverlap.agsContext, context);
	} else if (g_uavOverlap.nvSupported && g_uavOverlap.nvEnd && context) {
		g_uavOverlap.nvEnd(context);
	}
	uavOverlapActive = false;
}

void OrderIndependentTransparency::ClearShaderCache()
{
	psAT.detach();
	psVisualize.detach();
	psBlend.detach();
	psROV.detach();
	CompileShaders();
}

uint OrderIndependentTransparency::GetNodeCount() const
{
	uint nodes = std::clamp<uint>(settings.MaxLayers, 1, 32);
	return nodes % 4 == 0 ? nodes : nodes - nodes % 4 + 4;
}

void OrderIndependentTransparency::CompileShaders()
{
	if (settings.Method == Method::OIT_DISABLED)
		return;

	// OIT_NODE_COUNT = MaxLayers
	uint nodes = GetNodeCount();
	char nodesStr[4] = { 0 };
	std::to_chars(nodesStr, nodesStr + 4, nodes);
	const char* writeDepthDefine = settings.WriteDepth ? "1" : "0";

	logger::info("[OIT] Compiling Order Independent Transparency shaders, OIT_NODE_COUNT={}, OIT_WRITE_DEPTH={}...", nodesStr, writeDepthDefine);

	if (settings.Method == OIT_VISUALIZE && !psVisualize) {
		if (auto rawPtr = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\OIT\\OITResolve.ps.hlsl", { { "OIT_DEBUG", "1" } }, "ps_5_0"))) {
			psVisualize.attach(rawPtr);
		} else {
			logger::error("Failed to compile Order Independent Transparency debug pixel shader.");
		}
	}
	if (settings.Method == OIT_AT && !psAT) {
		if (auto rawPtr = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\OIT\\OITResolve.ps.hlsl", { { "OIT_AT", "1" }, { "OIT_NODE_COUNT", nodesStr }, { "OIT_WRITE_DEPTH", writeDepthDefine } }, "ps_5_0"))) {
			psAT.attach(rawPtr);
		} else {
			logger::error("Failed to compile Order Independent Transparency resolve pixel shader.");
		}
	}
	if (settings.Method == OIT_BLENDED && !psBlend) {
		if (auto rawPtr = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\OIT\\OITResolve.ps.hlsl", { { "OIT_BLENDED", "1" }, { "OIT_WRITE_DEPTH", writeDepthDefine } }, "ps_5_0"))) {
			psBlend.attach(rawPtr);
		} else {
			logger::error("Failed to compile Order Independent Transparency blend pixel shader.");
		}
	}
	if (settings.Method == OIT_RVO && !psROV) {
		if (auto rawPtr = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\OIT\\OITResolve.ps.hlsl", { { "OIT_ROV", "1" }, { "OIT_NODE_COUNT", nodesStr }, { "OIT_WRITE_DEPTH", writeDepthDefine } }, "ps_5_0"))) {
			psROV.attach(rawPtr);
		} else {
			logger::error("Failed to compile Order Independent Transparency ROV resolve pixel shader.");
		}
	}
}

void OrderIndependentTransparency::DisableForResourceFailure()
{
	headerBuffer.reset();
	nodesBuffer.reset();
	accumalationBuffer.reset();
	accumalationWaterBuffer.reset();
	revealageBuffer.reset();
	alphaDepth.reset();
	colorBuffer.reset();
	depthBuffer.reset();
	psVisualize = nullptr;
	psAT = nullptr;
	psBlend = nullptr;
	psROV = nullptr;
	depthStencilState = nullptr;
	wboitBlendState = nullptr;
	resolveBlendState = nullptr;
	resolveDepthStencilState = nullptr;
	rtvs.fill(nullptr);
	uavs.fill(nullptr);
	dsv = nullptr;
	inAlphaPass = false;
	closeEnough = false;
	uavsBound = false;

	settings.Method = Method::OIT_DISABLED;
	UpdateShaderConstantBuffer();
	if (UpdateShaderDefines()) {
		globals::shaderCache->Clear();
	}
	logger::error("[OIT] Disabled after resource setup failure.");
}

bool OrderIndependentTransparency::SetupPixelBuffers()
{
	auto* renderer = globals::game::renderer;
	auto& mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC mainDesc;
	REX::W32::AsReal(mainTex.texture)->GetDesc(&mainDesc);
	return SetupPixelBuffers(mainDesc.Width * mainDesc.Height);
}

static bool CreateStructBuffer(std::optional<Buffer>& buffer, std::string_view name, uint elements, uint size, bool counter = false)
{
	CD3D11_BUFFER_DESC bufferDesc(
		elements * size,
		D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		D3D11_USAGE_DEFAULT,
		0,
		D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
		size);
	try {
		buffer.emplace(bufferDesc);
	} catch (const DX::com_exception& e) {
		logger::error("Failed to create {} buffer: {}", name, e.what());
		return false;
	}
	buffer->resource->SetPrivateData(WKPDID_D3DDebugObjectName, (UINT)name.size(), name.data());

	CD3D11_SHADER_RESOURCE_VIEW_DESC srvDesc(
		D3D11_SRV_DIMENSION_BUFFER,
		DXGI_FORMAT_UNKNOWN,
		0, elements);

	try {
		buffer->CreateSRV(srvDesc);
	} catch (const DX::com_exception& e) {
		logger::error("Failed to create {} SRV: {}", name, e.what());
		buffer.reset();
		return false;
	}
	if (!buffer->srv) {
		logger::error("Failed to create {} SRV", name);
		buffer.reset();
		return false;
	}

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = DXGI_FORMAT_UNKNOWN;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.FirstElement = 0;
	uavDesc.Buffer.NumElements = elements;
	uavDesc.Buffer.Flags = counter ? D3D11_BUFFER_UAV_FLAG_COUNTER : 0;
	try {
		buffer->CreateUAV(uavDesc);
	} catch (const DX::com_exception& e) {
		logger::error("Failed to create {} UAV: {}", name, e.what());
		buffer.reset();
		return false;
	}
	if (!buffer->uav) {
		logger::error("Failed to create {} UAV", name);
		buffer.reset();
		return false;
	}
	return true;
}

bool OrderIndependentTransparency::SetupPixelBuffers(uint numElem)
{
	logger::info("[OIT] Requested Setup Pixel Buffers {} (method={})", numElem, (int)settings.Method);

	if (settings.Method == Method::OIT_DISABLED) {
		headerBuffer.reset();
		nodesBuffer.reset();
		accumalationBuffer.reset();
		accumalationWaterBuffer.reset();
		revealageBuffer.reset();
		alphaDepth.reset();
		colorBuffer.reset();
		depthBuffer.reset();
		featureCB.MaxListNodes = 0;
		return true;
	}

	if (!EnsureEngineTargets())
		return false;

	auto* renderer = globals::game::renderer;
	auto& mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC mainDesc{};
	REX::W32::AsReal(mainTex.texture)->GetDesc(&mainDesc);

	if (!alphaDepth.has_value()) {
		try {
			CreateTextureSR(alphaDepth, "OIT Alpha Depth", mainDesc, DXGI_FORMAT_R16_FLOAT);
		} catch (const DX::com_exception& e) {
			logger::error("Failed to create OIT alpha depth texture: {}", e.what());
			DisableForResourceFailure();
			return false;
		}
	}

	if (settings.Method != Method::OIT_BLENDED) {
		accumalationBuffer.reset();
		accumalationWaterBuffer.reset();
		revealageBuffer.reset();
	} else {
		headerBuffer.reset();
		if (!accumalationBuffer.has_value() || !accumalationWaterBuffer.has_value() || !revealageBuffer.has_value()) {
			try {
				CreateTextureSR(accumalationBuffer, "OIT Front Accumalation", mainDesc, DXGI_FORMAT_R16G16B16A16_FLOAT);
				CreateTextureSR(accumalationWaterBuffer, "OIT Accumalation", mainDesc, DXGI_FORMAT_R16G16B16A16_FLOAT);
				CreateTextureSR(revealageBuffer, "OIT Revealage", mainDesc, DXGI_FORMAT_R16G16B16A16_FLOAT);
			} catch (const DX::com_exception& e) {
				logger::error("Failed to create weighted blended OIT render targets: {}", e.what());
				DisableForResourceFailure();
				return false;
			}
		}
	}

	if (settings.Method != Method::OIT_RVO) {
		colorBuffer.reset();
		depthBuffer.reset();
	}
	if (settings.Method != Method::OIT_AT && settings.Method != Method::OIT_VISUALIZE) {
		nodesBuffer.reset();
		featureCB.MaxListNodes = 0;
	}

	if (settings.Method != Method::OIT_BLENDED && !headerBuffer.has_value()) {
		auto texDesc = mainDesc;
		texDesc.Format = DXGI_FORMAT_R32_UINT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		try {
			headerBuffer.emplace(texDesc);
			headerBuffer->resource->SetPrivateData(WKPDID_D3DDebugObjectName, (UINT)sizeof("OIT Header") - 1, "OIT Header");
			headerBuffer->CreateSRV(CD3D11_SHADER_RESOURCE_VIEW_DESC(D3D11_SRV_DIMENSION_TEXTURE2D, texDesc.Format));
			headerBuffer->CreateUAV(CD3D11_UNORDERED_ACCESS_VIEW_DESC(D3D11_UAV_DIMENSION_TEXTURE2D, texDesc.Format));
		} catch (const DX::com_exception& e) {
			logger::error("Failed to create OIT header texture @{}x{}: {}", mainDesc.Width, mainDesc.Height, e.what());
			DisableForResourceFailure();
			return false;
		}
	}

	if (settings.Method == Method::OIT_RVO) {
		uint NodeCount = GetNodeCount();
		uint colorBufferStride = sizeof(uint32_t) * 2 * NodeCount;
		uint depthBufferStride = sizeof(float) * NodeCount;
		uint colorBufferBytes = colorBufferStride * numElem;
		uint depthBufferBytes = depthBufferStride * numElem;
		if (!colorBuffer.has_value() || colorBuffer->desc.ByteWidth != colorBufferBytes || colorBuffer->desc.StructureByteStride != colorBufferStride ||
			!depthBuffer.has_value() || depthBuffer->desc.ByteWidth != depthBufferBytes || depthBuffer->desc.StructureByteStride != depthBufferStride) {
			logger::info("[OIT] Creating AOIT Buffers {} * {} (color={}B/px, depth={}B/px)", numElem, NodeCount, colorBufferStride, depthBufferStride);
			if (!CreateStructBuffer(colorBuffer, "OIT Color", numElem, colorBufferStride) ||
				!CreateStructBuffer(depthBuffer, "OIT Depth", numElem, depthBufferStride)) {
				DisableForResourceFailure();
				return false;
			}
		}
	} else if (settings.Method == Method::OIT_AT || settings.Method == Method::OIT_VISUALIZE) {
		uint BufferSize = settings.BufferSize * numElem;
		if (!nodesBuffer.has_value() || nodesBuffer->desc.ByteWidth != BufferSize * sizeof(FragmentListNode)) {
			logger::info("[OIT] Creating Fragment List Buffers {} * {}", numElem, settings.BufferSize);
			featureCB.MaxListNodes = BufferSize;
			// Do not set D3D11_BUFFER_UAV_FLAG_COUNTER: AMD DX11 drivers refuse to overlap PS draws
			// inside agsDriverExtensionsDX11_BeginUAVOverlap when a hidden UAV counter is bound.
			// Instead, nodesBuffer[0].next serves as the atomic node allocator in FragmentList.hlsli.
			if (!CreateStructBuffer(nodesBuffer, "OIT Nodes", BufferSize, sizeof(FragmentListNode), false)) {
				DisableForResourceFailure();
				return false;
			}
		}
	}
	return true;
}

enum AlphaBlendMode : uint32_t
{
	kAlpha = 1,                //  src.rgb * src.a + dst.rgb * (1 - src.a)
	kAdditive = 2,             //  src.rgb * src.a + dst.rgb *  1
	kMultiplicativeAlpha = 3,  //                    dst.rgb * (src.rgb + 1 - src.a)
	kMultiplicative = 4,       //                    dst.rgb *  src.rgb
};

void OrderIndependentTransparency::BindCaptureUAVs(ID3D11DeviceContext* context)
{
	if (uavsBound || settings.Method == Method::OIT_BLENDED)
		return;

	static constexpr UINT clearValuesHead[4] = { 0x0UL, 0x0UL, 0x0UL, 0x0UL };

	if (settings.WriteDepth) {
		auto* renderer = globals::game::renderer;
		auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto& mainCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_WATER_COPY];
		context->CopyResource(REX::W32::AsReal(mainCopy.texture), REX::W32::AsReal(mainDepth.texture));
	}

	context->ClearUnorderedAccessViewUint(headerBuffer->uav.get(), clearValuesHead);
	if ((settings.Method == Method::OIT_AT || settings.Method == Method::OIT_VISUALIZE) && nodesBuffer.has_value() && nodeCounterZeroBuffer) {
		static constexpr D3D11_BOX box16{ 0, 0, 0, sizeof(FragmentListNode), 1, 1 };
		context->CopySubresourceRegion(nodesBuffer->resource.get(), 0, 0, 0, 0, nodeCounterZeroBuffer.get(), 0, &box16);
	}

	const UINT uavCount = (settings.Method == Method::OIT_RVO) ? 3u : 2u;
	// Bind 0 RTVs during UAV capture: fragments are stored in UAVs and composited in EndAlphaGroup().
	// This avoids unnecessary ROP blending into 3 full-res RTVs and prevents Lighting.hlsl SV_Target2
	// normals from polluting kMAIN_ONLY_ALPHA.
	context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, dsv, 3, uavCount, uavs.data(), nullptr);
	uavsBound = true;

	// Enable vendor UAV overlap (AMD AGS / NVIDIA NVAPI) for both PPLL (atomics) and MLAB (hardware ROVs)
	BeginUAVOverlap(context);
}

void OrderIndependentTransparency::PreSetStateDirty()
{
	if (!inAlphaPass) {
		return;
	}
	globals::game::stateUpdateFlags->set(false, RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
	globals::game::stateUpdateFlags->set(false, RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE);
	if (settings.Method == Method::OIT_BLENDED || uavsBound)
		globals::game::stateUpdateFlags->set(false, RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);

	// Force depth to test only (not write)
	auto shadowState = globals::game::shadowState;
	auto& depthStencil = shadowState->GetRuntimeData().depthStencil;
	auto& depthStencilDepthMode = shadowState->GetRuntimeData().depthStencilDepthMode;

	depthStencil = 0;
	depthStencilDepthMode = RE::BSGraphics::DepthStencilDepthMode::kTest;
}

void OrderIndependentTransparency::PreRenderPass(RE::BSRenderPass* pass)
{
	if (!inAlphaPass || closeEnough || !pass || !pass->geometry)
		return;

	const auto viewPos = cameraWorldInverse * pass->geometry->worldBound.center;
	if (viewPos.y < settings.DistanceThreshold) {
		closeEnough = true;
		if (settings.Method != Method::OIT_BLENDED && !uavsBound) {
			BindCaptureUAVs(globals::d3d::context);
		}
		logger::debug("Close enough for OIT");
	}
}

void OrderIndependentTransparency::PreDrawHack()
{
	using enum State::ExtraFeatureDescriptors;
	static constexpr uint OITAddtiveDescriptor = std::to_underlying(OITAdditive);
	static constexpr uint OITMultiplicativeDescriptor = std::to_underlying(OITMultiplicative);
	static constexpr uint OITMultiplicativeAlphaDescriptor = std::to_underlying(OITMultiplicative) | std::to_underlying(OITAdditive);
	static constexpr uint OITDepthWriteDescriptor = std::to_underlying(OITDepthWrite);
	static constexpr uint OITDisabledDescriptor = std::to_underlying(OITDisabled);

	auto& descriptor = globals::state->permutationData.ExtraFeatureDescriptor;
	descriptor &= ~(OITAddtiveDescriptor | OITMultiplicativeDescriptor | OITDepthWriteDescriptor | OITDisabledDescriptor);

	if (!inAlphaPass) {
		return;
	}

	if (closeEnough && settings.Method != Method::OIT_BLENDED && !uavsBound) {
		// Fallback if a draw bypassed RenderPassImmediately and latched closeEnough in SetupGeometry:
		// only bind capture UAVs once BeginTechnique actually selected an OIT pixel shader.
		const auto* shader = globals::state->currentShader;
		const auto modDesc = globals::state->modifiedPixelDescriptor;
		const bool hasOitPs = shader &&
		                      ((shader->shaderType == RE::BSShader::Type::Lighting && (modDesc & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::OIT))) ||
								  (shader->shaderType == RE::BSShader::Type::Effect && (modDesc & static_cast<uint32_t>(SIE::ShaderCache::EffectShaderFlags::OIT))) ||
								  (shader->shaderType == RE::BSShader::Type::Particle && (modDesc & static_cast<uint32_t>(SIE::ShaderCache::ParticleShaderFlags::OIT))));
		if (hasOitPs) {
			BindCaptureUAVs(globals::d3d::context);
		}
	}

	if (!closeEnough || (settings.Method != Method::OIT_BLENDED && !uavsBound)) {
		descriptor |= OITDisabledDescriptor;
	}

	auto shadowState = globals::game::shadowState;
	auto& alphaBlendMode = shadowState->GetRuntimeData().alphaBlendMode;
	auto& depthStencilDepthMode = shadowState->GetRuntimeData().depthStencilDepthMode;

	if (alphaBlendMode > 4) [[unlikely]] {
		winrt::com_ptr<ID3D11BlendState> blend = nullptr;
		globals::d3d::context->OMGetBlendState(blend.put(), nullptr, nullptr);
		D3D11_BLEND_DESC desc;
		blend->GetDesc(&desc);

		auto dest = desc.RenderTarget[0].DestBlend;
		auto src = desc.RenderTarget[0].SrcBlend;
		auto op = desc.RenderTarget[0].BlendOp;

		logger::warn("unknown alpha blend mode {}, DestBlend {} , SrcBlend {}, Op {}", alphaBlendMode, magic_enum::enum_name(dest), magic_enum::enum_name(src), magic_enum::enum_name(op));
	}

	// Blend mode descriptors
	if (alphaBlendMode == AlphaBlendMode::kAdditive)
		descriptor |= OITAddtiveDescriptor;
	else if (alphaBlendMode == AlphaBlendMode::kMultiplicative)
		descriptor |= OITMultiplicativeDescriptor;
	else if (alphaBlendMode == AlphaBlendMode::kMultiplicativeAlpha)
		descriptor |= OITMultiplicativeAlphaDescriptor;

	// Setup depth write descriptor, depth write will be skipped in capture pass
	using enum RE::BSGraphics::DepthStencilDepthMode;
	if (depthStencilDepthMode == kWrite || depthStencilDepthMode == kTestWrite || drawWriteDepth) {
		descriptor |= OITDepthWriteDescriptor;
	}

	if (settings.Method == Method::OIT_BLENDED)
		globals::d3d::context->OMSetBlendState(wboitBlendState.get(), nullptr, 0xffffffff);

	if (settings.OverrideRenderTargets || !REL::Module::IsAE()) {
		if (settings.Method == Method::OIT_BLENDED)
			globals::d3d::context->OMSetRenderTargets((UINT)rtvs.size(), rtvs.data(), dsv);
		else if (uavsBound)
			globals::d3d::context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, dsv, 3, 2 + (settings.Method == OIT_RVO ? 1 : 0), uavs.data(), nullptr);
		else
			globals::d3d::context->OMSetRenderTargets(3, rtvs.data(), dsv);
	}
}

void OrderIndependentTransparency::SetupGeometry(RE::BSShader*, RE::BSRenderPass* pass, uint32_t)
{
	if (!inAlphaPass)
		return;

	if (pass->shaderProperty && pass->shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kZBufferWrite)) {
		drawWriteDepth = true;
	}

	if (!closeEnough && pass->geometry) {
		const auto viewPos = cameraWorldInverse * pass->geometry->worldBound.center;
		if (viewPos.y < settings.DistanceThreshold) {
			closeEnough = true;
			logger::debug("Close enough for OIT (SetupGeometry fallback)");
		}
	}
}

void OrderIndependentTransparency::RestoreGeometry(RE::BSShader*, RE::BSRenderPass*, uint32_t)
{
	drawWriteDepth = false;
}

enum class CameraInWaterState : std::uint32_t
{
	kAboveWater = 0,
	kPartiallyAboveWater = 1,
	kPartiallyUnderWater = 2,
	kUnderWater = 3
};

bool OrderIndependentTransparency::BeginAlphaGroup()
{
	EndWater();

	if (!engineTargetsInitialized || !alphaDepth.has_value() ||
		(settings.Method == Method::OIT_BLENDED && (!accumalationBuffer.has_value() || !accumalationWaterBuffer.has_value() || !revealageBuffer.has_value())) ||
		(settings.Method != Method::OIT_BLENDED && !headerBuffer.has_value()) ||
		((settings.Method == Method::OIT_AT || settings.Method == Method::OIT_VISUALIZE) && !nodesBuffer.has_value()) ||
		(settings.Method == Method::OIT_RVO && (!colorBuffer.has_value() || !depthBuffer.has_value()))) {
		if (!SetupPixelBuffers())
			return false;
	}

	if ((settings.Method == Method::OIT_AT && !psAT) ||
		(settings.Method == Method::OIT_BLENDED && !psBlend) ||
		(settings.Method == Method::OIT_VISUALIZE && !psVisualize) ||
		(settings.Method == Method::OIT_RVO && !psROV)) {
		CompileShaders();
	}

	// When player is swimming or underwater, water renders after the OIT pass
	auto& shaderManagerState = RE::BSShaderManager::State::GetSingleton();
	bool cameraUnderWater = shaderManagerState.cameraInWaterState >= std::to_underlying(CameraInWaterState::kPartiallyUnderWater) || shaderManagerState.GetWaterIntersect() > 0;

	cameraPos = Util::GetEyePosition();
	auto cameraWorld = RE::PlayerCamera::GetSingleton()->cameraRoot->world;
	cameraWorldInverse = cameraWorld.Invert();
	inAlphaPass = true;
	uavsBound = false;
	calls = 0;
	// don't need distance gating for blended OIT, whos cost does not scale with layers in the pixel
	closeEnough = settings.Method == Method::OIT_BLENDED || cameraUnderWater ||
	              settings.DistanceThreshold + 1.f >= Settings::InfDistanceThreshold;

	logger::debug("Beginning OIT alpha group camera pos = ({:.2f}, {:.2f}, {:.2f}), camera world position = ({:.2f}, {:.2f}, {:.2f})",
		cameraPos.x, cameraPos.y, cameraPos.z,
		cameraWorld.translate.x, cameraWorld.translate.y, cameraWorld.translate.z);

	auto* renderer = globals::game::renderer;
	ID3D11DeviceContext* context = globals::d3d::context;

	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	auto& TAAMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kTEMPORAL_AA_MASK];
	auto& alphaOnly = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN_ONLY_ALPHA];
	// Need to capture pre-water depth
	auto& preWaterDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	dsv = REX::W32::AsReal(preWaterDepth.readOnlyViews[0]);

	if (settings.Method == OIT_BLENDED) {
		if (settings.WriteDepth) {
			auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
			auto& mainCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_WATER_COPY];
			context->CopyResource(REX::W32::AsReal(mainCopy.texture), REX::W32::AsReal(mainDepth.texture));
		}

		static constexpr float clearAccum[4] = { 0, 0, 0, 0 };
		static constexpr float clearRevealage[4] = { 1, 1, 0, 1 };
		rtvs = { REX::W32::AsReal(main.RTV), REX::W32::AsReal(TAAMask.RTV), REX::W32::AsReal(alphaOnly.RTV), accumalationBuffer->rtv.get(), accumalationWaterBuffer->rtv.get(), revealageBuffer->rtv.get() };
		context->ClearRenderTargetView(rtvs[3], clearAccum);
		context->ClearRenderTargetView(rtvs[4], clearAccum);
		context->ClearRenderTargetView(rtvs[5], clearRevealage);
		context->OMSetRenderTargets((UINT)rtvs.size(), rtvs.data(), dsv);

		using globals::features::terrainBlending;
		ID3D11ShaderResourceView* waterDepthSrv = terrainBlending.loaded ? terrainBlending.depthSRVBackup : REX::W32::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
		context->PSSetShaderResources(58, 1, &waterDepthSrv);
		context->OMSetBlendState(wboitBlendState.get(), nullptr, 0xffffffff);
	} else if (settings.Method == OIT_RVO) {
		rtvs = { REX::W32::AsReal(main.RTV), REX::W32::AsReal(TAAMask.RTV), REX::W32::AsReal(alphaOnly.RTV) };
		uavs = { headerBuffer->uav.get(), colorBuffer->uav.get(), depthBuffer->uav.get() };
		if (closeEnough) {
			BindCaptureUAVs(context);
		} else {
			context->OMSetRenderTargets(3, rtvs.data(), dsv);
		}
	} else {
		if (headerBuffer->uav == nullptr || nodesBuffer->uav == nullptr) {
			logger::error("Failed to get UAVs for OIT capture pass.");
		}

		rtvs = { REX::W32::AsReal(main.RTV), REX::W32::AsReal(TAAMask.RTV), REX::W32::AsReal(alphaOnly.RTV) };
		uavs = { headerBuffer->uav.get(), nodesBuffer->uav.get(), nullptr };
		if (closeEnough) {
			BindCaptureUAVs(context);
		} else {
			// Distant draws before DistanceThreshold render directly with no UAVs bound, avoiding per-draw UAV barriers.
			context->OMSetRenderTargets(3, rtvs.data(), dsv);
		}
	}

	context->OMSetDepthStencilState(depthStencilState.get(), 0xFF);
	return true;
}

template <typename ShaderType, typename ViewType, size_t N>
struct ScopedShaderResource
{
	template <typename... TArgs>
	ScopedShaderResource(ShaderType*, ViewType* (&_views)[N], TArgs&&... _args)
	{
		if constexpr (std::is_same_v<ShaderType, ID3D11PixelShader>) {
			if constexpr (std::is_same_v<ViewType, ID3D11ShaderResourceView>) {
				globals::d3d::context->PSSetShaderResources(_args..., N, _views);
			} else if constexpr (std::is_same_v<ViewType, ID3D11RenderTargetView>) {
				globals::d3d::context->OMSetRenderTargets(N, _views, _args...);
			}
		}
	}

	~ScopedShaderResource()
	{
		ViewType* views[N] = { 0 };
		if constexpr (std::is_same_v<ShaderType, ID3D11PixelShader>) {
			if constexpr (std::is_same_v<ViewType, ID3D11ShaderResourceView>) {
				globals::d3d::context->PSSetShaderResources(0, N, views);
			} else if constexpr (std::is_same_v<ViewType, ID3D11RenderTargetView>) {
				globals::d3d::context->OMSetRenderTargets(N, views, nullptr);
			}
		}
	}
};

template <typename ShaderType, typename ViewType, size_t N, typename... TArgs>
ScopedShaderResource(ShaderType*, ViewType* (&)[N], TArgs&&...) -> ScopedShaderResource<ShaderType, ViewType, N>;

void OrderIndependentTransparency::EndAlphaGroup()
{
	inAlphaPass = false;
	closeEnough = false;
	const bool capturedWithUAVs = uavsBound;
	uavsBound = false;

	logger::debug("End OIT alpha group.");

	TracyD3D11Zone(globals::state->tracyCtx, "OIT Composite");
	ID3D11DeviceContext* context = globals::d3d::context;
	auto* renderer = globals::game::renderer;

	// First end UAV overlap scope and unbind resources from UAV in collection phase
	EndUAVOverlap(context);
	{
		if (settings.Method == OIT_BLENDED) {
			ID3D11RenderTargetView* _rtvs[6] = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
			context->OMSetRenderTargets(6, _rtvs, nullptr);
		} else if (capturedWithUAVs) {
			ID3D11RenderTargetView* _rtvs[3] = { nullptr, nullptr, nullptr };
			ID3D11UnorderedAccessView* _uavs[3] = { nullptr, nullptr, nullptr };
			context->OMSetRenderTargetsAndUnorderedAccessViews(3, _rtvs, nullptr, 3, 3, _uavs, nullptr);
		} else {
			ID3D11RenderTargetView* _rtvs[3] = { nullptr, nullptr, nullptr };
			context->OMSetRenderTargets(3, _rtvs, nullptr);
		}
	}
	{
		ID3D11ShaderResourceView* _srv = nullptr;
		context->PSSetShaderResources(58, 1, &_srv);
	}

	if (settings.Method != OIT_BLENDED && !capturedWithUAVs) {
		if (settings.WriteDepth && alphaDepth.has_value()) {
			static constexpr float clearAlphaDepth[4] = { 0, 0, 0, 0 };
			context->ClearRenderTargetView(alphaDepth->rtv.get(), clearAlphaDepth);
		}
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE);
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
		return;
	}

	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	auto& alpha = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN_ONLY_ALPHA];
	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto& mainDepthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_WATER_COPY];

	using globals::features::terrainBlending;
	ID3D11ShaderResourceView* waterDepthSrv = REX::W32::AsReal(mainDepth.depthSRV);
	// If we need to write depth in composition pass, we need to use the copied depth
	if (settings.WriteDepth)
		waterDepthSrv = REX::W32::AsReal(mainDepthCopy.depthSRV);
	// Water depth is rendered at kMain after water pass
	// But mainDepth.depthSRV was REDIRECTED by terrain blending to its own copy (for UAV access)
	// At this point, we need to access the actual main depth as SRV
	else if (terrainBlending.loaded)
		waterDepthSrv = terrainBlending.depthSRVBackup;

	ID3D11PixelShader* shader = nullptr;
	switch (settings.Method) {
	case Method::OIT_AT:
		shader = psAT.get();
		break;
	case Method::OIT_BLENDED:
		shader = psBlend.get();
		break;
	case Method::OIT_VISUALIZE:
		shader = psVisualize.get();
		break;
	case Method::OIT_RVO:
		shader = psROV.get();
		break;
	}

	if (!shader) {
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE);
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
		return;
	}

	// Set up viewport for fullscreen rendering
	float2 screenSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };

	D3D11_VIEWPORT viewport = {};
	viewport.TopLeftX = 0.0f;
	viewport.TopLeftY = 0.0f;
	viewport.Width = screenSize.x;
	viewport.Height = screenSize.y;
	viewport.MinDepth = 0.0f;
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);

	// Set up Input Assembler for fullscreen triangle
	context->IASetInputLayout(nullptr);
	context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
	context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	// Set up vertex shader
	context->VSSetShader(globals::features::upscaling.GetUpscaleVS(), nullptr, 0);

	// Set up rasterizer and blend states
	context->RSSetState(globals::features::upscaling.upscaleRasterizerState.get());
	context->OMSetBlendState(resolveBlendState.get(), nullptr, 0xffffffff);
	context->OMSetDepthStencilState(resolveDepthStencilState.get(), 1);

	// Set up pixel shader resources
	ID3D11RenderTargetView* _rtvs[3] = { REX::W32::AsReal(main.RTV), REX::W32::AsReal(alpha.RTV), alphaDepth->rtv.get() };
	ID3D11DepthStencilView* _dsv = nullptr;
	if (settings.WriteDepth) {
		_dsv = REX::W32::AsReal(mainDepth.views[0]);
	}
	static constexpr float clearAlphaDepth[4] = { 0, 0, 0, 0 };
	if (settings.WriteDepth) {
		context->ClearRenderTargetView(alphaDepth->rtv.get(), clearAlphaDepth);
	}
	ScopedShaderResource rtvGuard(shader, _rtvs, _dsv);

	context->PSSetShader(shader, nullptr, 0);

	if (settings.Method == Method::OIT_BLENDED) {
		ID3D11ShaderResourceView* srvs[4] = {
			waterDepthSrv,
			accumalationBuffer->srv.get(),
			accumalationWaterBuffer->srv.get(),
			revealageBuffer->srv.get()
		};
		ScopedShaderResource srvGuard(shader, srvs, 0);
		context->Draw(3, 0);
	} else {
		ID3D11ShaderResourceView* srvs[4] = { waterDepthSrv, headerBuffer->srv.get(), nullptr, nullptr };
		if (settings.Method == OIT_RVO) {
			srvs[2] = colorBuffer->srv.get();
			srvs[3] = depthBuffer->srv.get();
		} else {
			srvs[2] = nodesBuffer->srv.get();
		}
		ScopedShaderResource srvGuard(shader, srvs, 0);
		context->Draw(3, 0);
	}

	context->PSSetShader(nullptr, nullptr, 0);
	context->VSSetShader(nullptr, nullptr, 0);

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_VIEWPORT);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RASTER_DEPTH_BIAS);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
}

void OrderIndependentTransparency::BeginWater()
{
	if (settings.Method == Method::OIT_DISABLED || !engineTargetsInitialized || !alphaDepth.has_value())
		return;
	auto* renderer = globals::game::renderer;
	ID3D11DeviceContext* context = globals::d3d::context;
	auto& alpha = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN_ONLY_ALPHA];
	ID3D11ShaderResourceView* srv[] = { REX::W32::AsReal(alpha.SRV), settings.WriteDepth ? alphaDepth->srv.get() : nullptr };
	context->PSSetShaderResources(56, ARRAYSIZE(srv), srv);
}

void OrderIndependentTransparency::EndWater()
{
	ID3D11DeviceContext* context = globals::d3d::context;
	ID3D11ShaderResourceView* srv[] = { nullptr, nullptr };
	context->PSSetShaderResources(56, ARRAYSIZE(srv), srv);
}

void Main_RenderWorld_RenderTransparency::thunk(RE::BSShaderAccumulator* accumulator, uint32_t flags)
{
	using namespace std::chrono;
	using clock = high_resolution_clock;
	auto& oit = globals::features::orderIndependentTransparency;
	auto& hdr = globals::features::hdrDisplay;

	hdr.EnableCustomBlending(true);

	bool began = false;
	auto passBegin = clock::now();
	const bool isReflection = (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)) != 0;
	const bool isMainTarget = globals::game::shadowState->GetRuntimeData().renderTargets[0] == RE::RENDER_TARGETS::kMAIN;
	if (globals::shaderCache->IsEnabled() && globals::state->inWorld && !isReflection && isMainTarget && oit.loaded && oit.settings.Method != OrderIndependentTransparency::Method::OIT_DISABLED) {
		// Override the pixel shaders & OM state for OIT
		began = oit.BeginAlphaGroup();
	}

	// Render the alpha blending geometries
	{
		TracyD3D11Zone(globals::state->tracyCtx, "Transparency");
		const bool profilePass = globals::state->inWorld && !isReflection && isMainTarget;
		if (profilePass)
			globals::profiler->BeginPass(began ? "OIT::Capture" : "Transparency");
		(*func)(accumulator, flags);
		if (profilePass)
			globals::profiler->EndPass();
	}
	auto passEnd = clock::now();
	oit.passTime = duration_cast<duration<float, std::milli>>(passEnd - passBegin).count();

	if (began) {
		// OIT resolve and blend in image space
		globals::profiler->BeginPass("OIT::Resolve");
		oit.EndAlphaGroup();
		globals::profiler->EndPass();
		oit.compositeTime = duration_cast<duration<float, std::milli>>(clock::now() - passEnd).count();
	} else {
		oit.compositeTime = 0;
	}
	hdr.EnableCustomBlending(false);
}
