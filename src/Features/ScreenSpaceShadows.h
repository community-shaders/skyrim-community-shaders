#pragma once

#include <atomic>
#include <cstdint>
#include <map>

#include "Buffer.h"
#include "Snapshot/FrameSnapshot.h"
#include "HiZPyramid.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/Setting.h"

struct ScreenSpaceShadows : Feature
{
public:
	/** @brief Binds the shape settings to their frame variables. The global is the only instance. */
	ScreenSpaceShadows();

	virtual inline std::string GetName() override { return "Screen Space Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.screen_space_shadows.name", "Screen Space Shadows"); }
	virtual inline std::string GetShortName() override { return "ScreenSpaceShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SCREEN_SPACE_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.screen_space_shadows.description", "Screen Space Shadows enhances shadow quality by adding detailed contact shadows and improving shadow accuracy.\nThis technique adds fine-detail shadows that traditional shadow mapping might miss."),
			{ T("feature.screen_space_shadows.key_feature_1", "Enhanced contact shadows"),
				T("feature.screen_space_shadows.key_feature_2", "Improved shadow detail"),
				T("feature.screen_space_shadows.key_feature_3", "Better shadow accuracy"),
				T("feature.screen_space_shadows.key_feature_4", "Fine-scale shadow effects"),
				T("feature.screen_space_shadows.key_feature_5", "Configurable shadow contrast") } };
	}

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	/** @brief The settings block RaymarchCS reads, in RaymarchCB. Its layout is fixed. */
	struct GpuBendSettings
	{
		float SurfaceThickness = 0.02f;
		float BilinearThreshold = 0.02f;
		float ShadowContrast = 1.0f;
		uint Enable = 1;
		uint SampleCount = 1;
		uint pad0[3]{};
	};
	static_assert(sizeof(GpuBendSettings) == 32);

	/** @brief The CPU settings. Enable sets the raymarch pass, SampleCount the program. */
	struct BendSettings
	{
		float SurfaceThickness = 0.02f;
		float BilinearThreshold = 0.02f;
		float ShadowContrast = 1.0f;
		CS::Setting<std::uint32_t> Enable = 1;
		CS::Setting<std::uint32_t> SampleCount = 1;
	};

	BendSettings bendSettings;

	/** @brief The GPU block from the settings. */
	GpuBendSettings GetGpuSettings() const;

	/** @brief Contact shadows for clustered local lights (the sun stays on Bend), traced for every significant light without accumulation over frames. */
	struct LocalContactSettings
	{
		CS::Setting<bool> LocalContactEnable = true;  ///< On by default.
		CS::Setting<float> LocalContactStrength = 1.0f;
	};

	LocalContactSettings localContact;

	struct alignas(16) LocalContactCB
	{
		float FullSize[2];
		float OutputSize[2];
		float Strength;
		uint32_t NearestDepthMips;
		uint32_t pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(LocalContactCB);

	ConstantBuffer* localContactCB = nullptr;
	std::unique_ptr<Texture2D> localContactFilled;   ///< Half-resolution result before the blur.
	std::unique_ptr<Texture2D> localContactBlurred;  ///< Blurred result read by lighting at t46.
	HiZPyramid nearestDepth{ true };                 ///< Lets the trace skip empty space without missing thin occluders.
	/** @brief The object a light belongs to (chandelier, brazier), which must not shadow what the light reaches. */
	struct LightFixture
	{
		RE::ObjectRefHandle ref;
		uint32_t nextSearchFrame = 0;
		uint32_t lastSeenFrame = 0;
	};
	std::unordered_map<RE::NiLight*, LightFixture> lightFixtures;
	std::unique_ptr<Buffer> lightFixtureSpheres;  ///< Per Light Limit Fix light: camera-relative centre and radius, 0 = none.

	winrt::com_ptr<ID3D11ComputeShader> localContactShader;
	winrt::com_ptr<ID3D11ComputeShader> localContactFillShader;
	winrt::com_ptr<ID3D11ComputeShader> localContactBlurShader;
	Util::AsyncShaderSet pendingLocalContactShader;
	std::atomic_bool localContactInvalidateRequested{ false };
	std::uint64_t localContactFailureGeneration = UINT64_MAX;  ///< Compile failure generation of the last queued compile; UINT64_MAX queues one now.

	/** @brief Bounding sphere of an object that is small next to a light's reach, unlike the room around it; null for others. Game thread. */
	static const RE::NiBound* GetFixtureBound(RE::TESObjectREFR* a_ref, float a_lightRadius);
	/** @brief Finds the largest object whose bounding box contains the light. Most lights are separate references, so nothing else links them. Game thread. */
	static RE::ObjectRefHandle FindLightFixture(const RE::NiPoint3& a_position, float a_lightRadius);
	/** @brief Uploads the bounding sphere of every light's fixture, looking for missing fixtures about once a second. */
	void UpdateLightFixtures();
	/** @brief Creates the half-resolution local contact textures. */
	void CreateLocalContactTextures();
	/** @brief True once the trace, fill and blur shaders are ready; queues their compile if missing. False while compiling or after a failed compile (the pass then stays off). */
	bool LocalContactShadersReady();
	/**
	 * @brief Traces and blurs local-light contact shadows. Needs Light Limit Fix.
	 * @return False when the pass could not run; the caller then leaves t46 unbound so lighting skips it.
	 */
	bool DrawLocalContactShadows();

	struct alignas(16) RaymarchCB
	{
		// Runtime data returned from BuildDispatchList():
		float LightCoordinate[4];  // Values stored in DispatchList::LightCoordinate_Shader by BuildDispatchList()
		int WaveOffset[2];         // Values stored in DispatchData::WaveOffset_Shader by BuildDispatchList()

		// Renderer Specific Values:
		float FarDepthValue;   // Set to the Depth Buffer Value for the far clip plane, as determined by renderer projection matrix setup (typically 0).
		float NearDepthValue;  // Set to the Depth Buffer Value for the near clip plane, as determined by renderer projection matrix setup (typically 1).

		// Sampling data:
		float InvDepthTextureSize[2];  // Inverse of the texture dimensions for 'DepthTexture' (used to convert from pixel coordinates to UVs)
									   // If 'PointBorderSampler' is an Unnormalized sampler, then this value can be hard-coded to 1.
									   // The 'USE_HALF_PIXEL_OFFSET' macro might need to be defined if sampling at exact pixel coordinates isn't precise (e.g., if odd patterns appear in the shadow).

		float2 DynamicRes;

		GpuBendSettings settings;
	};
	STATIC_ASSERT_ALIGNAS_16(RaymarchCB);

	ID3D11SamplerState* pointBorderSampler = nullptr;

	ConstantBuffer* raymarchCB = nullptr;
	std::map<uint, winrt::com_ptr<ID3D11ComputeShader>> raymarchShaders;
	std::map<uint, std::string> raymarchSampleCountText;  // never cleared: queued compiles hold its pointers
	Util::AsyncShaderSet pendingRaymarchShaders;
	std::atomic_bool raymarchInvalidateRequested{ false };  ///< Set by ClearShaderCache, which the file watcher calls off the render thread.
	std::uint64_t raymarchFailureGeneration = 0;            ///< Compile failure generation at which failed variants were last retried.

	// Made by EnsureShadowTexture when the D3D11 path first runs; the ORG path uses a graph texture instead.
	Texture2D* screenSpaceShadowsTexture = nullptr;
	D3D11_TEXTURE2D_DESC shadowTextureDesc{};
	D3D11_SHADER_RESOURCE_VIEW_DESC shadowTextureSrvDesc{};

	/** @brief Creates the raymarch constant buffer and point border sampler, and sets up the ORG path when it is asked for. */
	virtual void SetupResources() override;

	/** @brief Creates the D3D11 shadow texture the first time the D3D11 path needs it. */
	void EnsureShadowTexture();

	/** @brief Draws the ImGui settings UI for screen-space shadow configuration. */
	virtual void DrawSettings() override;

	/** @brief Requests that every raymarch variant be dropped and recompiled; the render thread acts on it in GetComputeRaymarch. */
	virtual void ClearShaderCache() override;
	/** @brief Drops every raymarch variant and cancels queued compiles. Render thread only. */
	void InvalidateRaymarchShaders();
	/** @brief Calculates the resolution-scaled and quantized sample count for the raymarch shader. */
	uint GetScaledSampleCount();
	/** @brief The quantized sample count for a_multiplier (the setting, clamped to 1-4) at a_renderSize. */
	static uint ScaleSampleCount(uint a_multiplier, float2 a_renderSize);
	/**
	 * @brief Returns the raymarch variant for the current sample count, queueing it on the shader pool if missing.
	 * @return The variant, the closest ready one while it compiles, or nullptr before any is ready.
	 */
	ID3D11ComputeShader* GetComputeRaymarch();

	/** @brief Bend's dispatch list for this frame: each dispatch's constants and thread-group counts. */
	struct Dispatches
	{
		static constexpr uint32_t kMax = 8;  // Bend::DispatchList's capacity
		RaymarchCB constants[kMax]{};
		uint32_t groups[kMax][3]{};
		uint32_t count = 0;
	};

	/** @brief Whether the shadows are drawn this frame: the feature is enabled and a shader reads them. */
	bool ShouldDraw() const;

	/**
	* @brief Whether a shader reads the sun's or moon's contact shadows, in the adopted snapshot: under a full sky, outside interior
	* cells. An interior cell that shows its sky has a full one too, but there every reader skips them (SharedData::InInterior). A
	* worldspace without a sky keeps them, for its distant trees (DistantTree.hlsl).
	*/
	static bool SunShadowsRead();

	/**
	 * @brief This frame's raymarch dispatches, from the sun's direction and the render size (Util::RenderSize).
	 */
	Dispatches BuildDispatches() const;

	/** @brief Clears the shadow texture and dispatches shadow ray marching if conditions are met. Runs after every feature's Prepass. */
	virtual void PostPrepass() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Dispatches the Bend SSS compute shader to generate screen-space contact shadows. */
	void DrawShadows();

	virtual void RestoreDefaultSettings() override;
};
