#pragma once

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

	/** @brief Contact shadows for clustered local lights (the sun stays on Bend). Low traces one importance-sampled light per half-resolution pixel and accumulates over frames; Medium and High trace every significant light without accumulation, at half and full resolution. */
	struct LocalContactSettings
	{
		bool LocalContactEnable = true;           ///< On by default; Quality sets the cost.
		int LocalContactQuality = 1;              ///< 0 Low (8 steps), 1 Medium (12), 2 High (20, full resolution).
		float LocalContactLengthScale = 1.0f;     ///< Multiplies the trace length, which is the light radius at 1.
		float LocalContactThicknessScale = 2.0f;  ///< Multiplies the depth-derived occluder thickness.
		float LocalContactStrength = 1.0f;
		float LocalContactTemporalBlend = 0.85f;  ///< Low only.
	};

	LocalContactSettings localContact;

	struct alignas(16) LocalContactCB
	{
		float FullSize[2];
		float OutputSize[2];
		uint32_t StepCount;
		float LengthScale;
		float ThicknessScale;
		float Strength;
		float TemporalBlend;
		uint32_t HistoryValid;
		uint32_t pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(LocalContactCB);

	ConstantBuffer* localContactCB = nullptr;
	std::unique_ptr<Texture2D> localContactTextures[2];  ///< Accumulation ping-pong; [localContactCurrent] is this frame's result and next frame's history. Medium and High only have [0], which holds the trace.
	std::unique_ptr<Texture2D> localContactBlurred;      ///< Blurred result read by lighting at t46.
	int localContactBuiltQuality = -1;                   ///< Quality the textures and shaders were created for; -1 before the first use.
	uint32_t localContactCurrent = 0;
	bool localContactHistoryValid = false;
	uint32_t localContactSize[2] = {};
	winrt::com_ptr<ID3D11ComputeShader> localContactShader;
	winrt::com_ptr<ID3D11ComputeShader> localContactTemporalShader;
	winrt::com_ptr<ID3D11ComputeShader> localContactBlurShader;
	Util::AsyncShaderSet pendingLocalContactShader;
	std::atomic_bool localContactInvalidateRequested{ false };
	std::uint64_t localContactFailureGeneration = UINT64_MAX;  ///< Compile failure generation of the last queued compile; UINT64_MAX queues one now.

	/** @brief Creates the local contact textures for localContactBuiltQuality, replacing any others. */
	void CreateLocalContactTextures();
	/** @brief True once the trace and blur shaders are ready; queues their compile if missing. False while compiling or after a failed compile (the pass then stays off). */
	bool LocalContactShadersReady();
	/**
	 * @brief Traces, accumulates (Low only) and blurs local-light contact shadows. Needs Light Limit Fix.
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
