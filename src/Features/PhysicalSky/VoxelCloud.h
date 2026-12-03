#pragma once

#include "Ndf.h"
#include "Utils/Game.h"

// Scene endpoints hold placements, rather than interpolating the volume transform.
struct VoxelCloudPlacement
{
	std::string asset;
	std::string worldspace;
	bool enabled = true;
	float3 center = {};    // metres, Z relative to Physical Sky's worldspace height zero
	float3 rotation = {};  // degrees around X, Y, Z
	float scale = 1.f;
	float strength = 1.f;
	float density = 1.f;
	// Zero inherits the asset. The adjustment distance may itself be zero.
	float boxSize = 0.f;
	float noiseFrequency = 0.f;
	float noiseFrequencyAdjustmentDistance = -1.f;
	float noiseMipDistance = 0.f;
	int noiseMipsEnabled = -1;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(VoxelCloudPlacement, asset, worldspace, enabled, center, rotation, scale, strength, density, boxSize, noiseFrequency, noiseFrequencyAdjustmentDistance, noiseMipDistance, noiseMipsEnabled)

struct VoxelCloudAsset
{
	std::string name;
	std::string modeling = "Modeling.dds";
	std::string distance = "Distance.dds";
	float3 size = { 4096.f, 4096.f, 512.f };
	float boxSize = 0.f;  // Longest box axis; zero keeps the legacy explicit size
	float noiseFrequency = 1.2f;
	float noiseFrequencyAdjustmentDistance = 256.f;  // Reference high-quality frequency adjustment distance
	float noiseMipDistance = 1500.f;
	bool noiseMipsEnabled = true;
	VoxelCloudPlacement placement;
};
void from_json(const nlohmann::json& json, VoxelCloudAsset& asset);

struct VoxelCloudData
{
	float4 centerWeight;
	float4 axisX, axisY, axisZ;  // orthonormal local axes, inverse extent in w
	float4 parameters;           // native distance scale, density, reveal strength, asset slot
	float4 noise;                // frequency, inverse mip distance (zero disables), native adjustment distance, reserved
};
static_assert(sizeof(VoxelCloudData) == 96);

struct VoxelCloudManager
{
	static constexpr uint32_t kAssetSlots = 8;
	void LoadInstances();
	void Update(const SceneBlend& selection, const std::string& worldspace, bool enabled);
	void Bind() const;
	/** Load the shared noise independently of whether a voxel placement is active. */
	ID3D11ShaderResourceView* Noise();
	void UpdateLighting(ID3D11ComputeShader* shader, float3 direction);
	/**
	* @brief UpdateLighting's choice without its D3D11 work, for the render graph (ORGVolumetricClouds), which dispatches it.
	* @return The first slice and the slice count to update this frame, or nothing.
	*/
	std::optional<std::array<uint32_t, 2>> PlanLighting(float3 direction);
	/** @brief The placements as the data buffer holds them, for the render graph's latch. */
	const std::vector<VoxelCloudData>& Instances() const { return active; }
	/** @brief The render graph's: the lighting cache's contents are lost (a new target), so PlanLighting builds it all again. */
	void InvalidateLighting() { lightingValid = false; }
	void DrawSettings(SceneBlend& selection, const std::string& worldspace, float3 cameraMeters);
	uint32_t Count() const { return static_cast<uint32_t>(active.size()); }
	float2 Altitude() const { return altitude; }
	Util::ScreenRect ScreenRect(float bottomZ, uint32_t width, uint32_t height) const;
	/** @brief The views Bind binds at t60..t77: modeling 0-7, distance 0-7, the noise volume, the placements. */
	const std::array<ID3D11ShaderResourceView*, kAssetSlots * 2 + 2>& Bindings() const { return bindings; }
	/** @brief The noise volume if Noise() loaded it, else null. */
	ID3D11ShaderResourceView* LoadedNoise() const { return noiseVoxel.get(); }
	/** @brief The lighting cache (t85), null before UpdateLighting made it. */
	ID3D11ShaderResourceView* Lighting() const { return lighting ? lighting->srv.get() : nullptr; }

private:
	struct Resource
	{
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 2> views;
		bool attempted = false;
	};
	std::map<std::string, VoxelCloudAsset> assets;
	std::map<std::string, Resource> resources;
	std::vector<VoxelCloudData> active;
	std::array<ID3D11ShaderResourceView*, kAssetSlots * 2 + 2> bindings{};
	winrt::com_ptr<ID3D11ShaderResourceView> noiseVoxel;
	bool noiseAttempted = false;
	eastl::unique_ptr<StructuredBuffer> data;
	eastl::unique_ptr<Texture2D> lighting;
	eastl::unique_ptr<ConstantBuffer> lightingConstants;
	std::vector<VoxelCloudData> lightingGeometry;
	float3 lightingDirection{};
	uint32_t lightingNextSlice = 0, lightingRemaining = 0;
	bool lightingValid = false;
	uint32_t plannedSlices = 0;  // PlanLighting's lighting array size
	uint32_t capacity = 0;
	float2 altitude = {};
	std::string key, error;
	bool scanned = false;
	Resource& LoadResource(const std::string& id, const VoxelCloudAsset& asset);
	/** @brief Makes the lighting cache for the current placements (32 slices each) if it is missing or the wrong size. */
	void EnsureLighting();
};
