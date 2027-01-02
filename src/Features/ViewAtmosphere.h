#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Utils/Setting.h"

#include <array>
#include <cstdint>

namespace RenderGraph::Frame
{
	class Inputs;
}

class ViewAtmosphere : public Feature
{
public:
	ViewAtmosphere();

	std::string GetName() override { return "Atmosphere and Fog"; }
	std::string GetShortName() override { return "ViewAtmosphere"; }
	std::string GetDisplayName() override { return T("feature.view_atmosphere.name", "Atmosphere and Fog"); }
	std::string_view GetCategory() const override { return FeatureCategories::kSky; }
	bool IsCore() const override { return true; }
	bool IsAlwaysEnabled() const override { return true; }
	/** @brief Describes the shared volume and its quality controls. */
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;
	/** @brief Draws shared quality controls. */
	void DrawSettings() override;
	/** @brief Loads global volume quality settings. */
	void LoadSettings(json& value) override;
	/** @brief Saves global volume quality settings. */
	void SaveSettings(json& value) override;
	/** @brief Restores shared volume quality defaults. */
	void RestoreDefaultSettings() override;
	void SetupResources() override;
	/** @brief FeatureData's block. Its layout is fixed. AtmosphereGpuBlock fills every member. */
	struct alignas(16) GpuSettings
	{
		uint enabled;
		uint nearPixelSize;
		uint nearSlices;
		uint middlePixelSize;
		uint middleSlices;
		uint distantPixelSize;
		uint distantSlices;
		uint historyMissSamples;
		float nearRange;
		float localRange;
		float historyWeight;
		float sampleJitter;
		float shadowBias;
		float depthDistribution;
		float lookupJitter;
		float padding;
	};
	STATIC_ASSERT_ALIGNAS_16(GpuSettings);
	static_assert(sizeof(GpuSettings) == 64);

	/** @brief The toggle and the grid sizes change the frame's shape, so they are CS::Setting. */
	struct Settings
	{
		CS::Setting<std::uint32_t> enabled = 1;
		CS::Setting<std::uint32_t> nearPixelSize = 16;
		CS::Setting<std::uint32_t> nearSlices = 64;
		CS::Setting<std::uint32_t> middlePixelSize = 64;
		CS::Setting<std::uint32_t> middleSlices = 32;
		CS::Setting<std::uint32_t> distantPixelSize = 32;
		CS::Setting<std::uint32_t> distantSlices = 64;
		uint historyMissSamples = 4;
		float nearRange = 8000.0f;
		float localRange = 60000.0f;
		float historyWeight = 0.96f;
		float sampleJitter = 0.0f;
		float shadowBias = 0.002f;
		float depthDistribution = 8.0f;
		float lookupJitter = 1.0f;
	} settings;

	GpuSettings GetCommonBufferData() const;

	struct AtlasLayout
	{
		DirectX::XMUINT4 size[3];    // width, height, slices
		DirectX::XMUINT4 offset[3];  // the corner in the atlas
		DirectX::XMUINT4 atlas;
	};

	/** @brief For a revision's display size and settings, at most 8 M texels. Clamps the settings. */
	AtlasLayout LayoutAt(const RenderGraph::Frame::Inputs& a_in) const;

	/** @brief As in Common/ViewAtmosphere.hlsli. */
	struct Grid
	{
		DirectX::XMUINT4 size;
		DirectX::XMUINT4 offset;
		float4 depth;
	};
	/** @brief ViewAtmosphere::Data. All zero means no medium. */
	struct Parameters
	{
		Grid grids[3];
		DirectX::XMUINT4 atlas;
		DirectX::XMUINT4 flags;
		float4 history;
		float4x4 clipToWorld;
	};
	STATIC_ASSERT_ALIGNAS_16(Parameters);
	static_assert(sizeof(Grid) == 48 && sizeof(Parameters) == 256);

	/** @brief The bits of flags.z that ExponentialHeightFog::VolumetricFogInput's light inputs leave free. */
	enum MediumInput : std::uint32_t
	{
		kTerrainShadows = 256u,  // only for the histories: the shaders ask SharedData
		kEnvironment = 1024u,    // Dynamic Cubemaps' environment
	};

	/** @brief With the weight of a continuous history in history.x. flags.z is left zero. */
	Parameters ParametersFor(const AtlasLayout& a_layout, bool a_useFog) const;

	/** @brief At every Prepass: notes what the next revision's clients depend on. */
	void Prepare();
	/** @brief Reports whether post-water composition is available for the active media. */
	bool CompositeEnabled() const;
	/** @brief SharedData's PostWaterComposite: bit 0 while the composite runs, bit 1 while the shared volume is part of it. Stable within a frame. */
	std::uint32_t CompositeState() const;
	/** @brief Composes the finished medium once after water and before transparency. */
	void CompositeAfterWater();
	/** @brief The block Reflection.cs.hlsl reads, with flags.w = 1. */
	static std::array<std::uint32_t, 64> ReflectionParameters(bool a_useFog, std::uint32_t a_inputs);
	/** @brief Whether the shared volume replaces the fog's volumes and the AP shadow this frame. */
	bool IsPrepared() const;
};
