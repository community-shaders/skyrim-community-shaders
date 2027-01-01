#pragma once

#include "Ndf.h"

struct LocalNdfPlacement
{
	float4 rect = {};
	float4 altitude = {};
	std::vector<float4> layerWeights = std::vector<float4>(1);

	bool Empty() const { return altitude.z <= 0.f; }
};

struct LocalNdfManager
{
	void SetupResources();
	bool Update(const NdfSettings& settings, TextureManager& textures, const std::string& worldspace);
	void DrawSettings(NdfSettings& settings, const std::string& worldspace, float2 cameraMeters);
	void DrawDebug();
	/** @brief Lists the asset folders on a worker. */
	void RefreshAssets();
	static std::filesystem::path AssetPath(const std::string& asset);
	const LocalNdfPlacement& Placement() const { return placement; }
	uint64_t MapSet() const { return mapSet; }
	NdfTextureSet GetTextures() const;
	CloudTexture GetMaximum() const { return maximum; }

private:
	struct Parameters
	{
		float4 rect;
		float4 centerSize;
		float4 rotationWeights;
		float4 heightFeather;
		float4 altitude;
		uint32_t hasMask;
		uint32_t modelingAlpha;
		uint32_t dimension;
		uint32_t modelingBlend;
	};
	static_assert(sizeof(Parameters) == 96);
	CloudMap2D height, modeling, maximum;
	uint64_t mapSet = 0;
	std::vector<std::array<CloudTexture, 3>> mapSources;  // by slice, what the maps were made from
	LocalNdfPlacement placement;
	std::vector<std::string> assets;
	Util::FileRead<std::vector<std::string>> assetScan;
	std::vector<std::string> activeAssets;
	std::vector<std::string> rejectedAssets;
	std::string key;
	uint64_t textureRevision = 0;
	float effectiveTexelSize = 0.f;
	bool scanned = false;
};
