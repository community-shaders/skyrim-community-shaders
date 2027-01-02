#pragma once

#include "Buffer.h"
#include "Utils/FileLane.h"

#include <filesystem>
#include <memory>

namespace DirectX
{
	class ScratchImage;
}

/**
 * @brief Shared terrain heightmap for the current land worldspace, the one Terrain Shadows captured into the adopted snapshot.
 *
 * Decode normalised samples with lerp(GetPosRange().x, GetPosRange().y, sample).
 * GetZRange() returns the separate authored elevation bounds.
 */
class TerrainHeightMap
{
public:
	struct Metadata
	{
		std::wstring dir;
		std::string filename;
		std::string worldspace;
		float3 pos0, pos1;  // World-space top-left and bottom-right. Z decodes samples 0 and 1.
		float2 zRange;
		bool loadFailed = false;
	};

	/** @brief Scans heightmap directories once for DDS metadata. */
	void Discover();

	/**
	 * @brief Loads the current land worldspace's DDS if it differs from the cached map. The file is read off the
	 * render thread, and the first call after the read takes it and hands it to TerrainShadowsPasses. A failed load is retried once per
	 * entry into its worldspace.
	 */
	void LoadForCurrentWorldspace();

	/** @brief True when the cached map matches the current land worldspace. */
	bool IsReady() const;

	/** @brief True when a DDS was discovered for this worldspace, whether loaded or not. */
	bool Contains(const std::string& worldspace) const { return heightmaps.contains(worldspace); }

	/** @brief True when no DDS was discovered at all. */
	bool Empty() const { return heightmaps.empty(); }

	/** @brief The cached map's size, 0 before the first load. TerrainShadowsPasses holds its texture. */
	uint32_t GetWidth() const { return width; }
	uint32_t GetHeight() const { return height; }
	const Metadata* GetCached() const { return cachedHeightmap; }

	/** @brief World-to-heightmap scale: xy maps to UV, z to normalised elevation. */
	float3 GetScale() const;
	/** @brief UV offset that aligns heightmap texel centres with terrain vertices. */
	float2 GetOffset() const;
	/** @brief Authored elevation bounds, separate from the texture's normalisation range. */
	float2 GetZRange() const;
	/** @brief World-Z endpoints for decoding normalised texture samples. */
	float2 GetPosRange() const;

private:
	/** @brief Extracts world bounds from an xLODGen or legacy DDS filename. */
	void ParseHeightmapPath(std::filesystem::path p, bool xlodgen_style);

	bool discovered = false;
	Util::FileRead<std::shared_ptr<const DirectX::ScratchImage>> read;  // lastWorldspace's file, null when it could not be read
	std::string lastWorldspace;                                         // Land worldspace at the previous load call; empty in interiors.
	std::unordered_map<std::string, Metadata> heightmaps;
	Metadata* cachedHeightmap = nullptr;
	uint32_t width = 0;
	uint32_t height = 0;
};
