#pragma once

#include "Buffer.h"

/** @brief Provides downsampled VSM shadow maps for use by effects like particles and decals. */
struct VolumetricShadows : Feature
{
public:
	virtual inline std::string GetName() override { return "Volumetric Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.volumetric_shadows.name", "Volumetric Shadows"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "VolumetricShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "VOLUMETRIC_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual bool IsCore() const override { return true; }
	/** @brief Indicates this feature appears in the settings menu. */
	virtual bool IsInMenu() const override { return true; }

	static constexpr uint32_t kSharedShadowMapShaderSlot = 18;

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.volumetric_shadows.description", "Volumetric Shadows provides downsampled VSM shadow maps for use by effects like particles and decals.\nThis improves shadow quality on transparent objects with minimal performance impact."),
			{ T("feature.volumetric_shadows.key_feature_1", "Downsampled VSM shadows"),
				T("feature.volumetric_shadows.key_feature_2", "Gaussian blur filtering"),
				T("feature.volumetric_shadows.key_feature_3", "Multi-cascade support"),
				T("feature.volumetric_shadows.key_feature_4", "Optimized for effects rendering") } };
	};

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	// Compute shaders
	ID3D11ComputeShader* downsampleShadowMip0CS = nullptr;
	ID3D11ComputeShader* downsampleShadowMip1CS = nullptr;
	ID3D11ComputeShader* blurShadowHorizontalCS = nullptr;
	ID3D11ComputeShader* blurShadowVerticalCS = nullptr;

	ID3D11ShaderResourceView* shadowView = nullptr;

	// Downsampled shadow texture with 2 mip levels
	ID3D11Texture2D* shadowCopyTexture = nullptr;
	ID3D11ShaderResourceView* shadowCopySRV = nullptr;
	static inline ID3D11ShaderResourceView* boundSharedShadowMap = nullptr;  // the view last bound at t18, null included (DCLF names it to its views)
	ID3D11ShaderResourceView* shadowCopyMip0SRV = nullptr;
	ID3D11ShaderResourceView* shadowCopyMip1SRV = nullptr;
	ID3D11UnorderedAccessView* shadowCopyMip0UAV = nullptr;
	ID3D11UnorderedAccessView* shadowCopyMip1UAV = nullptr;
	uint32_t shadowCopyWidth = 0;
	uint32_t shadowCopyHeight = 0;

	// Temporary texture for blur intermediate result
	ID3D11Texture2D* shadowBlurTempTexture = nullptr;
	ID3D11ShaderResourceView* shadowBlurTempMip0SRV = nullptr;
	ID3D11ShaderResourceView* shadowBlurTempMip1SRV = nullptr;
	ID3D11UnorderedAccessView* shadowBlurTempMip0UAV = nullptr;
	ID3D11UnorderedAccessView* shadowBlurTempMip1UAV = nullptr;

	// Samplers
	ID3D11SamplerState* linearSampler = nullptr;

	/** @brief Draws the ImGui settings panel for volumetric shadows. */
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	/** @brief Creates GPU resources including samplers, compute shaders, and shadow textures. */
	virtual void SetupResources() override;
	/** @brief Releases and recompiles all compute shaders. */
	virtual void ClearShaderCache() override;

	/**
	 * @brief Copies and downsamples the directional shadow map (a_shadowMap, the shadow mask's t4: the cascades), then applies Gaussian
	 * blur filtering. At the sun's shadow mask draw (State::OnShadowMaskDraw).
	 */
	void CopyShadowLightData(ID3D11ShaderResourceView* a_shadowMap);

	struct Settings
	{
		bool FocusShadows = true;  // the engine's focus shadows: the high-resolution shadow maps around the player and nearby actors
	};
	Settings settings;

	/** @brief Draws the focus shadows toggle. */
	virtual void DrawSettings() override;
	/** @brief Reads the settings; a missing or malformed value keeps its default. Applies them once DataLoaded has run. */
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	/** @brief Saves the engine's focus target limit, which a CRT initializer copies from iNumFocusShadow:Display, and applies the settings. */
	virtual void DataLoaded() override;

	/** @brief Installs the engine hook for binding the shared shadow map SRV, and reserves the ORG path's anchor when it is on. */
	virtual void PostPostLoad() override;

	/** @brief Keeps the ORG path's engine imports current, in graph mode,, before its anchor runs. */
	virtual void EarlyPrepass() override;

private:
	/**
	 * @brief Writes the engine's focus target limit: its saved value with focus shadows on, 0 with them off. Takes effect in the next
	 * frame, in every mode. Does nothing before DataLoaded.
	 */
	void ApplyFocusShadows() const;

	std::optional<std::uint32_t> engineFocusLimit;  // the limit as the engine set it from the INI, saved at DataLoaded

	static void SetSharedShadowMapSRV(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_srv);
};
