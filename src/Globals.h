#pragma once

#include <atomic>
#include <d3d11.h>

struct CloudShadows;
struct DynamicCubemaps;
struct VolumetricShadows;
struct ExtendedHorizon;
struct ExtendedMaterials;
struct GrassCollision;
struct GrassLighting;
struct DrawcallLimitFix;
struct GrassOptimizations;
struct HairSpecular;
struct CameraLatencyFix;
struct IBL;
struct LightLimitFix;
struct LinearLighting;
struct LODBlending;
struct InteriorSun;
struct PhysicalSky;
struct ProceduralSun;
struct RealRain;
struct ScreenSpaceGI;
struct ScreenSpaceShadows;
struct Skylighting;
struct TerrainVariation;
struct SkySync;
struct SubsurfaceScattering;
struct TerrainBlending;
struct TerrainHelper;
struct TerrainShadows;
struct TreeWind;
struct UnifiedWater;
struct VolumetricLighting;
class ViewAtmosphere;
struct VRAMBudget;
struct TextureStreamingFeature;
struct WaterEffects;
struct PerformanceOverlay;
struct WetnessEffects;
struct WindFeature;
struct ExtendedTranslucency;
struct Upscaling;
class Profiler;
struct CSEditor;
struct Effects11;
struct ExponentialHeightFog;
struct HDRDisplay;
struct PostProcessing;
struct ScreenshotFeature;
struct Skin;
struct SceneManager;
struct ProceduralAurora;
struct AtmosphericOptics;

class State;
class Deferred;
struct TruePBR;
struct DeveloperTools;
struct GraphicsAPI;
class RenderDoc;
class RemoteControl;
class Menu;
class SceneSettingsManager;
class TerrainHeightMap;

namespace SIE
{
	class ShaderCache;
}

/**
 * @brief Initializes core singletons (ShaderCache, State, Menu, Deferred).
 */
void OnInit();

/**
 * @brief Resolves runtime game pointers, RTTI relocations, and D3D device references.
 */
void ReInit();

/**
 * @brief Caches late-binding game singletons (sky, INI settings). Not the player, whom a full reset replaces.
 */
void OnDataLoaded();

namespace globals
{
	/**
	 * @brief The engine's D3D11 pointers, handles of CS's own (EnginePorts/Tripwire): the device makes textures and buffers the graph can
	 * import, the context copies and clears, and drops every draw and dispatch. Not for new code: use the render graph.
	 */
	namespace d3d
	{
		extern ID3D11Device* device;
		extern ID3D11DeviceContext* context;
		extern IDXGISwapChain* swapChain;
	}

	namespace features
	{
		extern CloudShadows cloudShadows;
		extern DynamicCubemaps dynamicCubemaps;
		extern VolumetricShadows volumetricShadows;
		extern ExtendedHorizon extendedHorizon;
		extern ExtendedMaterials extendedMaterials;
		extern GrassCollision grassCollision;
		extern GrassLighting grassLighting;
		extern DrawcallLimitFix drawcallLimitFix;
		extern GrassOptimizations grassOptimizations;
		extern HairSpecular hairSpecular;
		extern CameraLatencyFix cameraLatencyFix;
		extern IBL ibl;
		extern LightLimitFix lightLimitFix;
		extern LinearLighting linearLighting;
		extern LODBlending lodBlending;
		extern InteriorSun interiorSun;
		extern PhysicalSky physicalSky;
		extern ProceduralSun proceduralSun;
		extern RealRain realRain;
		extern ScreenSpaceGI screenSpaceGI;
		extern ScreenSpaceShadows screenSpaceShadows;
		extern Skylighting skylighting;
		extern TerrainVariation terrainVariation;
		extern SkySync skySync;
		extern SubsurfaceScattering subsurfaceScattering;
		extern TerrainBlending terrainBlending;
		extern TerrainHelper terrainHelper;
		extern TerrainShadows terrainShadows;
		extern TreeWind treeWind;
		extern UnifiedWater unifiedWater;
		extern VolumetricLighting volumetricLighting;
		extern ViewAtmosphere viewAtmosphere;
		extern VRAMBudget vramBudget;
		extern TextureStreamingFeature textureStreaming;
		extern WaterEffects waterEffects;
		extern PerformanceOverlay performanceOverlay;
		extern WetnessEffects wetnessEffects;
		extern WindFeature wind;
		extern ExtendedTranslucency extendedTranslucency;
		extern Upscaling upscaling;
		extern HDRDisplay hdrDisplay;
		extern Effects11 effects11;
		extern DeveloperTools developerTools;
		extern GraphicsAPI graphicsAPI;
		// Developer Tools components, not features: driven by developerTools.
		extern RenderDoc renderDoc;
		extern RemoteControl remoteControl;
		extern ScreenshotFeature screenshotFeature;
		extern CSEditor csEditor;
		extern ExponentialHeightFog exponentialHeightFog;
		extern TruePBR truePBR;
		extern Skin skin;
		extern SceneManager sceneManager;
		extern PostProcessing postProcessing;
		extern ProceduralAurora proceduralAurora;
		extern AtmosphericOptics atmosphericOptics;

	}

	/** @brief GPU constant buffer layout matching Skyrim's per-frame camera data. */
	struct FrameBuffer
	{
		Matrix CameraView;
		Matrix CameraProj;
		Matrix CameraViewProj;
		Matrix CameraViewProjUnjittered;
		Matrix CameraPreviousViewProjUnjittered;
		Matrix CameraProjUnjitteredInverse;  // the engine writes the inverse first
		Matrix CameraProjUnjittered;
		Matrix CameraViewInverse;
		Matrix CameraViewProjInverse;
		Matrix CameraProjInverse;
		float4 CameraPosAdjust;
		float4 CameraPreviousPosAdjust;
		float4 FrameParams;
		float4 DynamicResolutionParams1;
		float4 DynamicResolutionParams2;
	};

	/** @brief One frame's camera data, laid out as the engine's per-frame constant buffer. */
	struct FrameBufferCache
	{
		FrameBuffer data;

		/** Gets the camera view matrix. */
		const Matrix& GetCameraView() const { return data.CameraView; }
		/** Gets the camera projection matrix. */
		const Matrix& GetCameraProj() const { return data.CameraProj; }
		/** Gets the combined camera view-projection matrix. */
		const Matrix& GetCameraViewProj() const { return data.CameraViewProj; }
		/** Gets the unjittered camera view-projection matrix. */
		const Matrix& GetCameraViewProjUnjittered() const { return data.CameraViewProjUnjittered; }
		/** Gets the previous frame's unjittered view-projection matrix. */
		const Matrix& GetCameraPreviousViewProjUnjittered() const { return data.CameraPreviousViewProjUnjittered; }
		/** Gets the unjittered camera projection matrix. */
		const Matrix& GetCameraProjUnjittered() const { return data.CameraProjUnjittered; }
		/** Gets the inverse camera view matrix. */
		const Matrix& GetCameraViewInverse() const { return data.CameraViewInverse; }
		/** Gets the inverse camera view-projection matrix. */
		const Matrix& GetCameraViewProjInverse() const { return data.CameraViewProjInverse; }
		/** Gets the inverse camera projection matrix. */
		const Matrix& GetCameraProjInverse() const { return data.CameraProjInverse; }
		/** Gets the camera position adjustment vector. */
		const float4& GetCameraPosAdjust() const { return data.CameraPosAdjust; }
		/** Gets the previous frame's camera position adjustment vector. */
		const float4& GetCameraPreviousPosAdjust() const { return data.CameraPreviousPosAdjust; }
		/** Gets the first set of dynamic resolution parameters. */
		const float4& GetDynamicResolutionParams1() const { return data.DynamicResolutionParams1; }
	};

	namespace game
	{
		extern RE::BSGraphics::RendererShadowState* shadowState;
		extern RE::BSGraphics::State* graphicsState;
		extern RE::BSGraphics::Renderer* renderer;
		extern RE::BSShaderManager::State* smState;
		extern RE::TES* tes;
		extern RE::MemoryManager* memoryManager;
		extern RE::INISettingCollection* iniSettingCollection;
		extern RE::INIPrefSettingCollection* iniPrefSettingCollection;
		extern RE::GameSettingCollection* gameSettingCollection;
		extern RE::BSUtilityShader* utilityShader;
		extern RE::Sky* sky;
		extern RE::UI* ui;
		extern RE::Calendar* calendar;
		extern RE::ImageSpaceManager* imageSpaceManager;
		extern std::atomic<bool> quitGame;

		extern RE::BSGraphics::PixelShader** currentPixelShader;
		extern RE::BSGraphics::VertexShader** currentVertexShader;

		extern RE::Setting* bEnableLandFade;
		extern REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> currentAccumulator;
	}

	namespace rtti
	{
		extern REL::Relocation<const RE::NiRTTI*> NiIntegerExtraDataRTTI;
		extern REL::Relocation<const RE::NiRTTI*> BSLightingShaderPropertyRTTI;
		extern REL::Relocation<const RE::NiRTTI*> BSWaterShaderPropertyRTTI;
		extern REL::Relocation<const RE::NiRTTI*> NiAlphaPropertyRTTI;
		extern REL::Relocation<const RE::NiRTTI*> NiSourceTextureRTTI;
		extern REL::Relocation<const RE::NiRTTI*> BSGrassShaderPropertyRTTI;
	}

	extern State* state;
	extern Deferred* deferred;
	extern Menu* menu;
	extern SIE::ShaderCache* shaderCache;
	extern Profiler* profiler;
	extern TerrainHeightMap* terrainHeightMap;
	extern SceneSettingsManager* sceneSettingsManager;

	/** @brief Initializes core singletons (ShaderCache, State, Menu, Deferred). Called once at plugin load. */
	void OnInit();
	/** @brief Resolves runtime game pointers, RTTI relocations, and D3D device references. Called when the renderer is ready. */
	void ReInit();
	/** @brief Caches late-binding game singletons (sky, INI settings) after Skyrim's data files are loaded. */
	void OnDataLoaded();
}
