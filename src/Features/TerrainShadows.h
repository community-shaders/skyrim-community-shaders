#pragma once

#include <cstdint>
#include <filesystem>
#include <span>

#include "Buffer.h"
#include "Snapshot/FrameSnapshot.h"
#include "Utils/Setting.h"

/** @brief Adds heightmap-based terrain shadow casting that updates dynamically with sun position. */
struct TerrainShadows : public Feature
{
public:
	/** @brief Binds the settings that shape the frame. */
	TerrainShadows();

	virtual inline std::string GetName() override { return "Terrain Shadows"; }
	virtual std::string GetDisplayName() override { return T("feature.terrain_shadows.name", "Terrain Shadows"); }
	/** @brief Returns the short identifier name. */
	virtual inline std::string GetShortName() override { return "TerrainShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "TERRAIN_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
	/** @brief Returns a description and list of key features for the UI summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.terrain_shadows.description", "Adds realistic shadow casting from terrain features using heightmap data to create accurate terrain shadows that enhance depth perception and visual realism."),
			{ T("feature.terrain_shadows.key_feature_1", "Heightmap-based terrain shadow calculation"),
				T("feature.terrain_shadows.key_feature_2", "Dynamic shadow updates based on sun position"),
				T("feature.terrain_shadows.key_feature_3", "Support for custom heightmap files"),
				T("feature.terrain_shadows.key_feature_4", "Real-time shadow preprocessing and computation"),
				T("feature.terrain_shadows.key_feature_5", "Integration with existing shadow systems") } };
	};

	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	struct Settings
	{
		CS::Setting<bool> EnableTerrainShadow = true;
		/** Leave loaded terrain out of the farthest sun shadow cascade and let the heightmap shadow it instead. */
		bool ReplaceFarCascadeTerrain = false;
	} settings;

	bool needPrecompute = false;
	uint shadowUpdateIdx = 0;
	std::uint32_t handledTimeJumpRefreshGeneration = 0;
	std::uint32_t handledHeightMapGeneration = 0;

	struct ShadowUpdateCB
	{
		float2 LightPxDir;   // direction on which light descends, from one pixel to next via dda
		float2 LightDeltaZ;  // per LightUVDir, upper penumbra and lower, should be negative
		uint StartPxCoord;
		float2 PxSize;
		float BlendWeight;
		float2 PosRange;
		float2 ZRange;
	} shadowUpdateCBData;
	static_assert(sizeof(ShadowUpdateCB) % 16 == 0);
	std::unique_ptr<ConstantBuffer> shadowUpdateCB = nullptr;

	struct alignas(16) PerFrame
	{
		uint EnableTerrainShadow;
		float3 Scale;
		float2 ZRange;
		float2 Offset;
		float ZBlur;   // world-space half-width of the shadow transition
		float2 UVMax;  // the heightmap's extent in the shadow height map's UVs: 1 on D3D11, less when the graph's larger texture holds it
		float pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	/** @brief Builds the per-frame constant buffer data with terrain shadow scale, offset, and z-range. */
	PerFrame GetCommonBufferData();

	/** @brief Terrain Shadows' snapshot block: the land worldspace and the sun light's direction, captured on the game thread. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::TerrainShadows;

		std::string landWorldspace;        // the editor ID of the worldspace that provides the land data, empty for none
		bool sunLight = false;             // the shadow scene node has a directional sun light
		RE::NiPoint3 sunLightDirection{};  // its world direction (NiDirectionalLight::GetWorldDirection)
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block. Registered with Snapshot::RegisterCapture in PostPostLoad. Game thread. */
	static void Capture(Snapshot::Builder& a_builder);

	winrt::com_ptr<ID3D11ComputeShader> shadowUpdateProgram = nullptr;

	std::unique_ptr<Texture2D> texShadowHeight = nullptr;

	/** @brief The shadow height map's view that t60 binds, on whichever path holds it; null before one exists. */
	ID3D11ShaderResourceView* GetShadowHeightSRV() const;

	/** @brief Checks whether a valid heightmap is loaded for the current worldspace. */
	bool IsHeightMapReady();
	/** @brief Checks whether shadows are enabled and the shadow height texture is computed for the current heightmap. */
	bool IsShadowMapReady();

	/** @brief Discovers heightmaps and creates constant buffers and compute shaders. */
	virtual void SetupResources() override;

	/** @brief Compiles the shadow update compute shader from HLSL source. */
	void CompileComputeShaders();

	/** @brief Draws the ImGui settings panel for Terrain Shadows configuration. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	/** @brief Loads heightmaps, precomputes shadow textures, and updates shadows in the early prepass. */
	virtual void EarlyPrepass() override;
	/** @brief What the feature decided and from what, for a diagnostic capture. Render thread. */
	std::string DescribeState() const;
	/** @brief Installs event-driven time-change hooks. */
	virtual void PostPostLoad() override;
	/** @brief Registers engine time-change and player-cell event handlers. */
	virtual void DataLoaded() override;
	/** @brief Requests celestial synchronization after loading an existing save. */
	virtual void GameLoaded() override;
	/** @brief Creates the shadow height texture after a new heightmap is loaded. */
	void Precompute();
	/**
	 * @brief Dispatches the shadow update compute shader using the current sun direction.
	 * @param a_refreshImmediately Whether to update the full map without temporal blending.
	 * @return True when the compute dispatch was submitted.
	 */
	bool UpdateShadow(bool a_refreshImmediately);

	/**
	 * @brief Runs the shadow update's stripes on D3D11, one dispatch a stripe, when the D3D11 textures hold the heightmap.
	 * @return True when the dispatches were issued.
	 */
	bool DispatchShadowUpdate(std::span<const ShadowUpdateCB> a_dispatches, uint a_groups);

	/** @brief Binds the shadow height texture to shader resource slots for reflection rendering. */
	virtual void ReflectionsPrepass() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual inline void RestoreDefaultSettings() override { settings = {}; }
	/** @brief Releases the cached shadow update compute shader and recompiles it. */
	virtual void ClearShaderCache() override;
	virtual bool IsCore() const override { return true; };
};