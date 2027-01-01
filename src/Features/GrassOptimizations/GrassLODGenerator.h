#pragma once

#include "GrassMeshLibrary.h"

/** @brief Builds a simpler mesh for grass types that ship no LOD model. */
namespace GrassLODGenerator
{
	/** @brief A grass mesh copied out of engine memory for the loader thread. */
	struct Source
	{
		std::vector<uint8_t> vertices;
		std::vector<uint16_t> indices;
		uint32_t uvOffset = 0;
		std::string diffusePath;
		float alphaRef = 0.0f;
		bool mayBeComplex = false;
		float complexThreshold = 0.0f;
		GrassMeshLibrary::LODMesh lod;  // Carries the values the LOD keeps from the source mesh.
	};

	/** @brief Copies a bucket's mesh, or returns nothing when its layout is not supported. Render thread only. */
	std::optional<Source> Capture(const GrassDrawResources& resources);

	/** @brief Builds the LOD in source.lod, ready only when a simpler mesh looks close enough. Runs on the loader thread. */
	void Build(Source& source, const std::string& stem);
}
