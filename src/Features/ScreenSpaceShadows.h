#pragma once

#include <array>
#include <atomic>
#include <map>

#include "Buffer.h"
#include "Utils/AsyncShaderSet.h"

struct ScreenSpaceShadows : Feature
{
public:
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

	struct BendSettings
	{
		float SurfaceThickness = 0.02f;
		float BilinearThreshold = 0.02f;
		float ShadowContrast = 1.0f;
		uint Enable = 1;
		uint SampleCount = 1;
		uint pad0[3];
	};

	BendSettings bendSettings;

	/** @brief Short shadows of clustered local lights. The surfaces in the depth buffer block a light as discs, without accumulation over frames. The sun stays on Bend. */
	struct LocalContactSettings
	{
		bool LocalContactEnable = true;  ///< On by default.
		float LocalContactStrength = 1.0f;
		float LocalContactDistance = 1.0f;   ///< How far from a surface objects shadow it, in metres.
		float LocalContactThickness = 4.6f;  ///< Assumed depth of objects, in units.
	};

	LocalContactSettings localContact;

	static constexpr float CONTACT_MAX_DISTANCE = 4096.0f;  ///< Mirrors MAX_DISTANCE in LocalContactCS.hlsl.

	struct alignas(16) LocalContactCB
	{
		float FullSize[2];
		float OutputSize[2];
		float Strength;
		float Thickness;
		float Distance;  ///< In units
		float pad;
	};
	STATIC_ASSERT_ALIGNAS_16(LocalContactCB);

	ConstantBuffer* localContactCB = nullptr;
	std::unique_ptr<Buffer> localContactLights;       ///< LightLimitFix::contactLights.
	std::unique_ptr<Texture2D> localContactSurfaces;  ///< Depth and normal at half resolution.
	std::unique_ptr<Texture2D> localContactTraced;    ///< Two lights per texel with their visibility, before the blur.
	std::unique_ptr<Texture2D> localContactTexture;   ///< Half-resolution result, read by lighting at t46.
	std::array<uint32_t, 2> localContactSize{};       ///< Texels of it in use at the last render size.

	enum LocalContactShader : uint32_t
	{
		kSurfaces,
		kTrace,
		kBlur,
		kLocalContactShaders
	};
	std::array<winrt::com_ptr<ID3D11ComputeShader>, kLocalContactShaders> localContactShaders;
	Util::AsyncShaderSet pendingLocalContactShader;
	std::atomic_bool localContactInvalidateRequested{ false };
	std::uint64_t localContactFailureGeneration = UINT64_MAX;  ///< Compile failure generation of the last queued compile; UINT64_MAX queues one now.

	/** @brief Uploads the lights that cast contact shadows. @return False when none of them reaches a place in view. */
	bool UploadContactLights();
	/** @brief Creates the textures and the light buffer of the local contact passes. */
	void CreateLocalContactResources();
	/** @brief True once every shader is ready; queues their compile if missing. False while compiling or after a failed compile (the pass then stays off). */
	bool LocalContactShaderReady();
	/**
	 * @brief Traces the shadows of local lights. Needs Light Limit Fix.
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

		BendSettings settings;
	};
	STATIC_ASSERT_ALIGNAS_16(RaymarchCB);

	ID3D11SamplerState* pointBorderSampler = nullptr;

	ConstantBuffer* raymarchCB = nullptr;
	std::map<uint, winrt::com_ptr<ID3D11ComputeShader>> raymarchShaders;
	std::map<uint, std::string> raymarchSampleCountText;  // never cleared: queued compiles hold its pointers
	Util::AsyncShaderSet pendingRaymarchShaders;
	std::atomic_bool raymarchInvalidateRequested{ false };  ///< Set by ClearShaderCache, which the file watcher calls off the render thread.
	std::uint64_t raymarchFailureGeneration = 0;            ///< Compile failure generation at which failed variants were last retried.

	Texture2D* screenSpaceShadowsTexture = nullptr;

	/** @brief Creates the raymarch constant buffer, point border sampler, and shadow output texture. */
	virtual void SetupResources() override;

	/** @brief Draws the ImGui settings UI for screen-space shadow configuration. */
	virtual void DrawSettings() override;

	/** @brief Requests that every raymarch variant be dropped and recompiled; the render thread acts on it in GetComputeRaymarch. */
	virtual void ClearShaderCache() override;
	/** @brief Drops every raymarch variant and cancels queued compiles. Render thread only. */
	void InvalidateRaymarchShaders();
	/** @brief Calculates the resolution-scaled and quantized sample count for the raymarch shader. */
	uint GetScaledSampleCount();
	/**
	 * @brief Returns the raymarch variant for the current sample count, queueing it on the shader pool if missing.
	 * @return The variant, the closest ready one while it compiles, or nullptr before any is ready.
	 */
	ID3D11ComputeShader* GetComputeRaymarch();

	/** @brief Clears the shadow texture and dispatches shadow ray marching if conditions are met. Runs after every feature's Prepass. */
	virtual void PostPrepass() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Dispatches the Bend SSS compute shader to generate screen-space contact shadows. */
	void DrawShadows();

	virtual void RestoreDefaultSettings() override;
};
