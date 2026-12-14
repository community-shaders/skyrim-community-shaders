#pragma once

struct LinearLighting : Feature
{
	static LinearLighting* GetSingleton()
	{
		static LinearLighting singleton;
		return &singleton;
	}

	virtual inline std::string GetName() override { return "Linear Lighting"; }
	virtual std::string GetDisplayName() override { return T("feature.linear_lighting.name", "Linear Lighting"); }
	virtual inline std::string GetShortName() override { return "LinearLighting"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.linear_lighting.description", "Linear Lighting does internal color space conversion to improve lighting calculation accuracy."),
			{ T("feature.linear_lighting.key_feature_1", "Managed color input encoding"),
				T("feature.linear_lighting.key_feature_2", "Corrects lighting calculations"),
				T("feature.linear_lighting.key_feature_3", "Makes PBR really work") } };
	};

	/**
	* @brief Whether an Effect or particle shader draw sets State::ExtraShaderDescriptors::SourceAlphaBlend, which decodes its alpha: the
	* alpha property blends by a source alpha that is not premultiplied.
	* @param a_propertyFlags The shader property's flags.
	* @param a_alphaFlags The alpha property's flags, 0 without one.
	*/
	static constexpr bool DecodesSourceAlpha(std::uint64_t a_propertyFlags, std::uint16_t a_alphaFlags)
	{
		using Function = RE::NiAlphaProperty::AlphaFunction;
		const auto source = static_cast<Function>((a_alphaFlags >> 1) & 0xF), destination = static_cast<Function>((a_alphaFlags >> 5) & 0xF);
		return !(a_propertyFlags & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kPremultAlpha)) && (a_alphaFlags & 1u) &&
		       source == Function::kSrcAlpha && (destination == Function::kInvSrcAlpha || destination == Function::kOne);
	}

	/** @brief ENABLE_LL is a compile-time define; emit it only when the feature is enabled. */
	virtual inline std::string_view GetShaderDefineName() override { return "ENABLE_LL"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return IsLinearLightingActive(); }
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetCommonShaderDefines() override;

	static constexpr float FireEffectCurveMin = 0.1f;
	static constexpr float FireEffectCurveMax = 8.0f;

	struct Settings
	{
		uint enableACEScg = false;
		float gameGamma = 1.6f;
		float diffuseGamma = 2.2f;
		float diffuseMidReflectance = 0.2871746f;
		float diffuseWhiteReflectance = 1.0f;

		// Lighting multipliers
		float directionalLightMult = 1.0f;
		float pointLightMult = 1.0f;
		float ambientMult = 1.0f;
		float emitColorMult = 1.0f;
		float glowmapMult = 0.66f;

		// Effect multipliers
		float effectLightingMult = 0.32f;
		float membraneEffectMult = 1.0f;
		float bloodEffectMult = 1.0f;
		float projectedEffectMult = 1.0f;
		float deferredEffectMult = 1.0f;
		float otherEffectMult = 1.0f;

		// Effect classes Effects 11 derives from shader flags
		float particleEffectMult = 1.0f;
		float lightSpriteEffectMult = 1.0f;
		float fireEffectMult = 1.0f;
		float fireEffectCurve = 1.0f;
	} settings;

	struct alignas(16) PerFrameData
	{
		uint isMainOrLoadingMenu;
		float diffuseGamma;
		float directionalLightMult;
		float pointLightMult;
		float ambientMult;
		float glowmapMult;
		float effectLightingMult;
		float membraneEffectMult;
		float bloodEffectMult;
		float projectedEffectMult;
		float deferredEffectMult;
		float otherEffectMult;
		float particleEffectMult;
		float lightSpriteEffectMult;
		float fireEffectMult;
		float fireEffectCurve;
		float diffuseCurve;
		float diffuseWhiteReflectance;
		float2 pad;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrameData);

	/** @brief Draws the ImGui settings UI for color management and lighting multiplier configuration. */
	virtual void DrawSettings() override;
	virtual void PostSetupResources() override;
	/** @brief Applies pending shader settings at the frame boundary. */
	virtual void Reset() override;
	virtual void ClearShaderCache() override;
	virtual void ModifySharedLighting(SharedLighting& lighting) override;
	virtual void Load() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void RestoreDefaultSettings() override;

	/** @brief Populates and returns the per-frame constant buffer data with color-management and multiplier settings. */
	PerFrameData GetCommonBufferData();

	bool IsLinearLightingActive() const;
	bool IsACEScgActive() const { return IsLinearLightingActive() && configuredACEScg; }
	RE::NiColor SRGBToWorking(RE::NiColor color) const;
	void SRGBToWorking(float* color) const;
	/** @brief The working space conversion for a given space, whatever the feature's state. Any thread. */
	static void SRGBToWorking(float* color, bool acescg);
	/** @brief The light's colour in the working space; a_diffuse stands for the light's diffuse when given (a published value). */
	RE::NiColor LightColorToWorking(const RE::NiLight* light, bool effect = false, const RE::NiColor* a_diffuse = nullptr) const;
	bool IsSunlightOverridden(const RE::NiLight* light) const;
	/** @brief Whether any light currently carries a working-space sunlight override. */
	bool HasSunlightOverride() const { return workingSunlight != nullptr; }
	float GetSunlightScale(const RE::NiLight* light) const;
	/** @brief Puts a working-space colour into the light in place of the engine's own, which ClearSunlightColor gives back. */
	void SetSunlightColor(RE::NiLight* light, RE::NiColor color);
	void ClearSunlightColor(RE::NiLight* light);

	/** @brief The light's diffuse as the engine set it, whatever override it carries now. */
	RE::NiColor EngineLightColor(const RE::NiLight* light) const;

	/** @brief The shader manager's ambient values. */
	struct EngineAmbient
	{
		RE::NiTransform directional;
		RE::NiColorA specular;
	};
	/** @brief The ambient as the engine computes it from its own colours, before any conversion to the working space. */
	EngineAmbient GetEngineAmbient() const;
	/** @brief Keeps the unconverted ambient beside the converted one the shader manager holds; none when that one is the engine's. */
	void SetEngineAmbient(const std::optional<EngineAmbient>& ambient) { engineAmbient = ambient; }

private:
	void ApplyGameGamma();

	std::string gameGammaDefine = "1.6";
	float configuredGameGamma = 1.6f;
	bool applyGameGamma = false;
	const RE::NiLight* workingSunlight = nullptr;
	RE::NiColor workingSunlightColor{};
	RE::NiColor engineSunlightColor{};  // workingSunlight's diffuse before the override
	std::optional<EngineAmbient> engineAmbient;

	bool configuredLinearLighting = false;
	bool configuredACEScg = false;
	bool resourcesReady = false;
};
