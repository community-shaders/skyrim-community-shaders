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

struct VoxelCloudSet
{
	std::vector<VoxelCloudData> active;
	float2 altitude = {};

	uint32_t Count() const { return static_cast<uint32_t>(active.size()); }
	bool Empty() const { return active.empty(); }
	Util::ScreenRect ScreenRect(float bottomZ, uint32_t width, uint32_t height) const;
};

struct VoxelCloudManager
{
	static constexpr uint32_t kAssetSlots = 8;
	/** @brief Reads the instance files on a worker. The last assets stay until then. */
	void LoadInstances();
	void Update(const SceneBlend& selection, const std::string& worldspace, bool enabled);
	/** Load the shared noise independently of whether a voxel placement is active. Null until a worker read it. */
	const CloudFile& Noise();
	/** @brief The first slice and the slice count of the lighting cache to build for the drawn clouds this frame, if any. */
	std::optional<std::array<uint32_t, 2>> PlanLighting(const VoxelCloudSet& drawn, float3 direction);
	/** @brief The run that builds the planned slices was committed. */
	void LightingBuilt(uint32_t count);
	const VoxelCloudSet& Clouds() const { return clouds; }
	uint64_t MapSet() const { return mapSet; }
	/** @brief The lighting cache is a new texture, so PlanLighting builds it all again. */
	void InvalidateLighting() { lightingValid = false; }
	void DrawSettings(SceneBlend& selection, const std::string& worldspace, float3 cameraMeters);
	// From t60 on: modeling 0-7, distance 0-7, the noise volume.
	const std::array<CloudFile, kAssetSlots * 2 + 1>& Bindings() const { return bindings; }
	const CloudFile& LoadedNoise() const { return noiseVoxel; }
	// t85, null before the first placement.
	CloudTexture Lighting() const { return lighting; }

private:
	// An asset's volumes (modeling, distance), or the noise volume.
	struct Volumes
	{
		std::array<CloudFile, 2> files;
		std::string error;
	};
	struct Resource
	{
		std::array<CloudFile, 2> files;
		Util::FileRead<Volumes> read;
		bool attempted = false;
	};
	struct AssetFiles
	{
		std::map<std::string, VoxelCloudAsset> assets;
		std::string error;
	};
	static AssetFiles ReadAssets();
	void TakeLoaded();
	std::map<std::string, VoxelCloudAsset> assets;
	std::map<std::string, Resource> resources;
	VoxelCloudSet clouds;
	uint64_t mapSet = 0;
	std::array<CloudFile, kAssetSlots * 2 + 1> bindings{};
	CloudFile noiseVoxel;
	Util::FileRead<Volumes> noiseRead;
	bool noiseAttempted = false;
	Util::FileRead<AssetFiles> assetRead;
	CloudMap2D lighting;
	std::vector<VoxelCloudData> lightingGeometry;
	float3 lightingDirection{};
	uint32_t lightingNextSlice = 0, lightingRemaining = 0;
	bool lightingValid = false;
	uint32_t plannedSlices = 0;  // of the last PlanLighting
	std::string key, error;
	bool scanned = false;
	Resource& LoadResource(const std::string& id, const VoxelCloudAsset& asset);
};
