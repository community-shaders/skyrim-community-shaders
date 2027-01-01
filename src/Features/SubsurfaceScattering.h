#pragma once

#include "Buffer.h"
#include "Utils/Game.h"
#include "Utils/Setting.h"

#define SSSS_N_SAMPLES 21

/** @brief Simulates light penetration through translucent materials like skin using screen-space blur techniques. */
struct SubsurfaceScattering : Feature
{
public:
	SubsurfaceScattering();

	struct DiffusionProfile
	{
		float BlurRadius;
		float Thickness;
		float3 Strength;
		float3 Falloff;
	};

	enum ScatterMode : int
	{
		kPreScatter = 0,
		kPostScatter = 1,
		kPreAndPostScatter = 2,
	};

	struct Settings
	{
		CS::Setting<std::uint32_t> EnableCharacterLighting = 0;
		CS::Setting<float> CharacterLightingStrength = 1.0f;
		CS::Setting<int> SSMode = 1;
		int ScatterMode = kPreAndPostScatter;
		DiffusionProfile BaseProfile{ 1.0f, 1.0f, { 0.48f, 0.41f, 0.28f }, { 0.56f, 0.56f, 0.56f } };
		DiffusionProfile HumanProfile{ 1.0f, 1.0f, { 0.48f, 0.41f, 0.28f }, { 1.0f, 0.37f, 0.3f } };
		uint BurleySamples = 16;
		float4 MeanFreePathBase = { 0.56f, 0.56f, 0.56f, 2.67f };
		float4 MeanFreePathHuman = { 1.0f, 0.37f, 0.3f, 2.67f };
	};

	Settings settings;

	float CharacterLightingStrengthOriginal = -1.0f;

	struct alignas(16) Kernel
	{
		float4 Sample[SSSS_N_SAMPLES];
	};
	STATIC_ASSERT_ALIGNAS_16(Kernel);

	/**
	 * @brief Where the passes run: up to kMax rects that do not overlap, each starting on an 8x8 group. Characters far apart get a rect each,
	 * so the passes skip the pixels between them.
	 */
	struct SkinRects
	{
		static constexpr std::size_t kMax = 8;

		std::array<Util::ScreenRect, kMax> rects{};
		std::size_t count = 0;

		/** @brief Covers a_rect too, with at most a_limit rects: it joins the rects it overlaps, or the one that grows least. */
		void Add(Util::ScreenRect a_rect, std::size_t a_limit = kMax);
	};

	struct alignas(16) BlurCB
	{
		Kernel BaseKernel;
		Kernel HumanKernel;
		float4 BaseProfile;
		float4 HumanProfile;
		float SSSS_FOVY;
		uint BurleySamples;
		uint ScatterMode;
		uint pad;
		float4 MeanFreePathBase;
		float4 MeanFreePathHuman;
		uint SkinRects[SkinRects::kMax][4];
	};
	STATIC_ASSERT_ALIGNAS_16(BlurCB);

	BlurCB blurCBData{};

	/** @brief Kernel offset range of the separable blur, in kernel units. */
	static constexpr float kKernelRange = SSSS_N_SAMPLES > 20 ? 3.0f : 2.0f;

	bool updateKernels = true;
	/**
	 * @brief The render size pixels that hold the frame's skin, in at most a_limit rects, with a_reach world units around each object. The
	 * whole render size while an object's bound is unknown, none when no skin is in view. Set at Drawcall Limit Fix's install. It
	 * takes the list its colour commit made, so it answers once a frame. Render thread.
	 */
	SkinRects (*skinRects)(float a_reach, std::size_t a_limit) = nullptr;

	RE::BGSKeyword* isBeastRaceKeyword = nullptr;

	virtual inline std::string GetName() override { return "Subsurface Scattering"; }
	virtual std::string GetDisplayName() override { return T("feature.subsurface_scattering.name", "Subsurface Scattering"); }
	/** @brief Returns the short identifier name. */
	virtual inline std::string GetShortName() override { return "SubsurfaceScattering"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SSS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }

	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.subsurface_scattering.description", "Subsurface Scattering simulates light penetration through translucent materials like skin, creating more realistic character lighting.\nThis technique makes organic materials appear more lifelike and natural."),
			{ T("feature.subsurface_scattering.key_feature_1", "Realistic skin lighting"),
				T("feature.subsurface_scattering.key_feature_2", "Light penetration simulation"),
				T("feature.subsurface_scattering.key_feature_3", "Separate profiles for different materials"),
				T("feature.subsurface_scattering.key_feature_4", "Enhanced character appearance"),
				T("feature.subsurface_scattering.key_feature_5", "Configurable scattering properties") } };
	};

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	virtual void SetupResources() override;
	/** @brief Makes the kernels again after a settings change. */
	virtual void Reset() override;

	/** @brief Writes the adopted settings into the engine's character light. Main thread, once per game update after the capture. */
	void ApplyCharacterLight(bool a_enabled, float a_strength);
	virtual void RestoreDefaultSettings() override;

	/** @brief Draws the ImGui settings panel for Subsurface Scattering configuration. */
	virtual void DrawSettings() override;

	/**
	 * @brief Evaluates a Gaussian function modulated by a diffusion profile's falloff.
	 * @param a_profile The diffusion profile providing falloff parameters.
	 * @param variance The Gaussian variance.
	 * @param r The radial distance from the sample center.
	 * @return Per-channel Gaussian weights.
	 */
	float3 Gaussian(DiffusionProfile& a_profile, float variance, float r);

	/**
	 * @brief Computes a multi-Gaussian skin diffusion profile at the given distance.
	 * @param a_profile The diffusion profile providing falloff parameters.
	 * @param r The radial distance from the sample center.
	 * @return Per-channel profile weights combining multiple Gaussian terms.
	 */
	float3 Profile(DiffusionProfile& a_profile, float r);

	/**
	 * @brief Precomputes a separable SSS blur kernel from a diffusion profile.
	 * @param a_profile The diffusion profile to generate the kernel from.
	 * @param kernel Output kernel structure populated with sample offsets and weights.
	 */
	void CalculateKernel(DiffusionProfile& a_profile, Kernel& kernel);

	/** @brief This frame's constants. a_mode: the SSMode the passes run (0 separable, 1 Burley). */
	BlurCB BuildBlurConstants(int a_mode);

	/** @brief The render size pixels the passes run over: the frame's skin, and around it what the blur reads. Once a frame, as skinRects. */
	SkinRects FrameSkinRects(int a_mode) const;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Looks up the beast race keyword after game data is loaded. */
	virtual void DataLoaded() override;
	virtual void FormsUnloading() override;
	virtual void FormsReloaded() override;
};
