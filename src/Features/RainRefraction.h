#pragma once

#include "RainRefraction/TextureFootprint.h"

#include <winrt/base.h>

/**
 * @brief Renders rain as refractive drops that reflect and refract the Dynamic Cubemaps environment.
 * While Effects 11 is active its preset owns the settings and supplies the raindrop texture.
 */
struct RainRefraction : Feature
{
public:
	virtual bool IsCore() const override { return true; }

	virtual inline std::string GetName() override { return "Rain Refraction"; }
	virtual std::string GetDisplayName() override { return T("feature.rain_refraction.name", "Rain Refraction"); }
	virtual inline std::string GetShortName() override { return "RainRefraction"; }
	virtual inline std::string_view GetShaderDefineName() override { return "RAIN_REFRACTION"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override { return a_type == RE::BSShader::Type::Particle; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.rain_refraction.description", "Renders rain as refractive drops that reflect and refract the surrounding environment."),
			{ T("feature.rain_refraction.key_feature_1", "Raindrop normal map with Fresnel reflection and refraction from Dynamic Cubemaps"),
				T("feature.rain_refraction.key_feature_2", "Adjustable motion stretch and transparency"),
				T("feature.rain_refraction.key_feature_3", "Driven by the Effects 11 preset and its enbraindrops.png while Effects 11 is active") } };
	}

	static constexpr float kMinMotionStretch = 0.01f;
	static constexpr float kMaxMotionStretch = 3.0f;
	/** @brief Drops fall at multiples of 1 / kFallSpeedSteps of the rain's speed. Mirrors Raindrop::SpeedSteps in Particle.hlsl. */
	static constexpr int kFallSpeedSteps = 8;

	static constexpr float kMinVisibility = 1.0f;
	static constexpr float kMaxVisibility = 32.0f;
	/** @brief Daylight needs several times night's opacity for drops to show against a lit backdrop. */
	static constexpr float kMaxRainVisibility = 256.0f;
	/** @brief Sun heights (sine of its elevation) over which visibility blends from the night value to the day value: about -6 to +6 degrees. */
	static constexpr float kNightSunHeight = -0.1f;
	static constexpr float kDaySunHeight = 0.1f;
	static constexpr int kMaxDropDensity = 16;
	static constexpr float kMinShellDensity = 0.05f;
	static constexpr float kMaxShellDensity = 1.0f;
	static constexpr float kMinRainRate = 0.5f;
	static constexpr float kMaxRainRate = 100.0f;
	/** @brief Rain rate in mm/h at which DropDensity copies are drawn: heavy rain. */
	static constexpr float kReferenceRainRate = 25.0f;

	/**
	 * @brief User settings. Enable, MotionStretch and MotionTransparency mirror the Effects 11 preset's [RAIN] keys, which
	 * replace them while Effects 11 is active; the rest have no preset counterpart and apply in both modes. Scene settings
	 * can override any of them per weather, so storms and drizzle each get their own rain.
	 */
	struct Settings
	{
		bool Enable = false;
		float MotionStretch = 1.0f;
		float MotionTransparency = 0.0f;
		bool Layers = true;                ///< Draw the rain shells that fill in the drops the engine's rain volume lacks
		float RainRate = 25.0f;            ///< mm/h; sets the drop sizes and how many drops the copies and shells draw
		float RainVisibilityDay = 64.0f;   ///< Opacity gain on each near drop with the sun up; 1 is a drop's physical share of the pixels it crosses
		float RainVisibilityNight = 9.0f;  ///< Opacity gain with the sun down, where a dark backdrop lets fainter drops show
		int DropDensity = 8;               ///< Copies of the engine's rain volume drawn at kReferenceRainRate, the engine's own included
		float ShellVisibility = 6.0f;      ///< Opacity gain on each streak in the rain shells; 1 is physical
		float ShellDensity = 0.5f;         ///< Share of real rain's drop count the rain shells draw
	} settings;

	/** @brief Feature buffer data, matching RainRefractionSettings in SharedData.hlsli; Enable is cleared when the raindrop texture or blend state is missing. */
	struct PerFrame
	{
		uint Enable;
		float MotionStretch;
		float MotionTransparency;
		float FallPhase;                     ///< The reference drop's fall at its terminal velocity, wrapped over kFallSpeedSteps cubes
		float4 TextureBounds{ 0, 0, 1, 1 };  ///< UV rectangle of the raindrop texture's alpha coverage
		float2 TextureRadiusScale{ 1, 1 };   ///< Billboard half-extents per unit drop radius
		float RainVisibility;                ///< RainVisibilityDay and RainVisibilityNight blended by the sun's height
		float ShellVisibility;
		float4 DropVelocity{};  ///< xy: the engine's wind drift, z: the reference drop's terminal fall, in world units per real second; w: 1 once measured
		float RainRate;         ///< mm/h
		float ShellDensity;
		float2 pad1{};
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	/** @brief A loaded raindrop texture, or the reason it failed to load. */
	struct RaindropTexture
	{
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		RainRefractionTexture::Footprint footprint;
		std::string status;  ///< Failure reason; empty when loaded
	};

	RaindropTexture defaultRaindrops;  ///< Bundled with the feature
	RaindropTexture presetRaindrops;   ///< enbraindrops.png from the Effects 11 preset

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;
	/** @brief Loads the bundled default raindrop texture. */
	virtual void SetupResources() override;

	/** @brief Shader data for the current frame, taken from the Effects 11 preset while IsManagedByENB(). */
	PerFrame GetCommonBufferData();
	/** @brief Returns true while Effects 11 is active, which then owns the rain settings. */
	bool IsManagedByENB() const;
	/** @brief The preset's raindrop texture while managed by ENB and it loaded, otherwise the bundled default; null if neither loaded. */
	ID3D11ShaderResourceView* GetRaindropSRV() const;
	/** @brief Loads enbraindrops.png from the Effects 11 preset folder; called whenever a preset is applied. */
	void LoadPresetRaindrops(const std::filesystem::path& a_presetPath);

	/** @brief Binds the vertex shader feature buffers for rain passes, plus the raindrop texture while refraction is active, and measures the rain's motion. */
	void ModifyParticle(RE::BSRenderPass* a_pass);
	/** @brief Switches refractive rain passes to alpha blending. */
	void ParticleShaderHacks();
	/** @brief Redraws the engine's rain volume right after its own draw until the drop count matches DropDensity at the rain rate, each copy shifted by its own offset in the shader. */
	void DrawDropCopies();
	/** @brief Draws the rain shells right after the engine's rain draw, while its targets, depth and precipitation occlusion are still bound. */
	void DrawRainLayers();
	virtual void ClearShaderCache() override;

private:
	/** @brief Returns true when the current particle pass is rain and refractive rain is active this frame. */
	bool IsRefractiveRainPass();
	/** @brief Blends the day and night rain visibility by the sun's height, geometrically so the gain eases evenly through twilight. */
	float GetRainVisibility() const;
	/** @brief Measures how far the engine moved the rain volume since the previous frame, per real second, from the emitter's offset. */
	void MeasureDropVelocity(RE::BSRenderPass* a_pass);
	/** @brief Compiles the rain shell shaders on first use; they stay null if compilation failed, which skips the shells. */
	void EnsureLayerShaders();

	// Rain shells. Mirrors RainLayers::ShellCount and RainLayers::Segments in RainRefraction/Layers.hlsl.
	static constexpr UINT kLayerShellCount = 3;
	static constexpr UINT kLayerSegments = 64;
	static constexpr UINT kLayerSceneDepthSlot = 4;  ///< Mirrors TexSceneDepth in RainRefraction/Layers.hlsl
	winrt::com_ptr<ID3D11VertexShader> layersVS;
	winrt::com_ptr<ID3D11PixelShader> layersPS;
	winrt::com_ptr<ID3D11RasterizerState> layersRasterizerState;
	winrt::com_ptr<ID3D11DepthStencilState> layersDepthState;  ///< The rain's depth state with depth writes off
	D3D11_DEPTH_STENCIL_DESC layersDepthDesc{};                ///< What layersDepthState was made from
	bool layerShadersRequested = false;
	Util::FrameChecker layersChecker;

	// Drop copies. The engine's volume holds about 1000 drops in 18.5 m, thousands of times fewer than heavy rain has;
	// each copy adds the volume again. Mirrors RainCopy in Particle.hlsl.
	static constexpr UINT kDropCopySlot = 7;
	winrt::com_ptr<ID3D11Buffer> dropCopyBuffer;  ///< Holds the copy flag; bound only during the copy draw, so the engine's draw reads 0
	Util::FrameChecker dropCopiesChecker;

	winrt::com_ptr<ID3D11BlendState> alphaBlendState;

	// The feature buffer is rebuilt several times per frame and the particle hooks run per pass
	PerFrame perFrameCache{};
	Util::FrameChecker perFrameCacheChecker;

	// Rain motion: the emitter's offset last frame, and the smoothed velocity it gives; used by the next frame's buffer
	RE::NiPoint3 lastCompositeOffset{};
	float4 dropVelocity{};
	double fallPhase = 0.0;
	bool hasLastCompositeOffset = false;
	Util::FrameChecker dropVelocityChecker;
};
