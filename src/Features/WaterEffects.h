#pragma once

#include "Buffer.h"
#include <array>
#include <cstdint>
#include <winrt/base.h>

/** @brief Enhances water rendering with realistic caustics and underwater lighting effects. */
struct WaterEffects : Feature
{
public:
	winrt::com_ptr<ID3D11ShaderResourceView> causticsView;
	winrt::com_ptr<ID3D11SamplerState> causticsSampler;
	virtual inline std::string GetName() override { return "Water Effects"; }
	virtual std::string GetDisplayName() override { return T("feature.water_effects.name", "Water Effects"); }
	/** @brief Returns the short identifier used for file paths and logging. */
	virtual inline std::string GetShortName() override { return "WaterEffects"; }
	virtual inline std::string_view GetShaderDefineName() override { return "WATER_EFFECTS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kWater; }

	/** @brief Returns a summary description and list of key features for the UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.water_effects.description", "Water Effects enhances water rendering with realistic caustics and underwater lighting effects.\nThis feature adds dynamic light patterns and improved water visual quality."),
			{ T("feature.water_effects.key_feature_1", "Realistic water caustics"),
				T("feature.water_effects.key_feature_2", "Enhanced underwater lighting"),
				T("feature.water_effects.key_feature_3", "Dynamic light patterns on water surfaces"),
				T("feature.water_effects.key_feature_4", "Improved water visual fidelity"),
				T("feature.water_effects.key_feature_5", "Atmospheric underwater effects") } };
	};

	// Slot = cell coord mod MaskSlots: a pure function of world position.
	static constexpr int MaskSlots = 32;
	static constexpr int MaskTexelsPerCell = 64;
	static constexpr int MaskResolution = MaskSlots * MaskTexelsPerCell;
	static constexpr int MaskRadius = MaskSlots / 2;

	winrt::com_ptr<ID3D11Texture2D> waterMaskTex;
	winrt::com_ptr<ID3D11ShaderResourceView> waterMaskView;
	// Absolute world Z where water exists, else the no-water sentinel.
	std::array<float, static_cast<size_t>(MaskResolution) * MaskResolution> waterMaskData{};
	std::array<std::int64_t, MaskSlots * MaskSlots> waterMaskSlotCell{};
	int waterMaskSlotCursor = 0;
	bool waterMaskReady = false;
	RE::TESWorldSpace* maskWorldSpace = nullptr;

	struct WaterSurfaceSnapshot
	{
		struct Rect
		{
			float centerX;
			float centerY;
			float halfX;
			float halfY;
		};
		float surfaceZ;
		std::vector<Rect> rects;
		float sphereX = 0.0f;
		float sphereY = 0.0f;
		float sphereRadius = 0.0f;
		bool hasSphere = false;
	};
	std::vector<WaterSurfaceSnapshot> waterSurfaceSnapshot;
	std::uint32_t frameCounter = 0;
	std::uint32_t snapshotFrame = 0xFFFFFFFFu;

	// .x = exterior water height, .y = tile terrain-resolved (1) or flowmap fallback (0).
	winrt::com_ptr<ID3D11Texture2D> waterCellHeightTex;
	winrt::com_ptr<ID3D11ShaderResourceView> waterCellHeightView;
	std::array<float, static_cast<size_t>(MaskSlots) * MaskSlots * 2> waterCellHeightData{};
	std::array<std::int64_t, MaskSlots * MaskSlots> waterCellHeightSlotCell{};

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	struct alignas(16) FrameCB
	{
		// x = flowmap width, y = flowmap height, z = flowmap offsetX, w = flowmap offsetY
		float FlowMap[4];
		// x = sun shadow bound, y = world-locked data bound (both 0/1)
		float Frame[2];
		float Reserved[2];
	};
	STATIC_ASSERT_ALIGNAS_16(FrameCB);

	ConstantBuffer* frameCB = nullptr;

	static constexpr int PointLightSlots = 4;
	static constexpr int PointLightSurfaceSlots = 4;

	// b7. Positions are ABSOLUTE world space; the shader adds CameraPosAdjust.
	struct alignas(16) PointLightCB
	{
		// x = active light count, y = active surface count
		float Counts[4];
		// Per light: xyz = absolute position, w = reach (radius, capped)
		float Lights[PointLightSlots][4];
		// Per light: xyz = colour times fade (linear), w = unused
		float LightColors[PointLightSlots][4];
		// Per surface: x = centre X, y = centre Y, z = half extent X, w = half extent Y
		float Surfaces[PointLightSurfaceSlots][4];
		// One absolute water surface Z per component.
		float SurfaceHeights[PointLightSurfaceSlots];
	};
	STATIC_ASSERT_ALIGNAS_16(PointLightCB);

	ConstantBuffer* pointLightCB = nullptr;

	void SetupWaterMask();
	void UpdateWaterMask();
	// False = cell not usable yet (not loaded).
	bool BuildWaterMaskTile(int a_slotX, int a_slotY, int a_cellX, int a_cellY);
	void SnapshotWaterSurfaces();

	/** @brief Loads the water caustics DDS texture from disk. */
	virtual void SetupResources() override;

	/** @brief Binds the caustics texture SRV to the pixel shader for the current frame. */
	virtual void Prepass() override;

	void BindCompute();
	void UpdatePointLightCB();

	virtual bool IsCore() const override { return true; };
};
