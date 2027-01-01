#pragma once

#include <DirectXMath.h>

#include <cstdint>
#include <vector>

/** @brief Builds a far clump from a grass mesh that has no LOD model. */
namespace GrassClump
{
	struct Vertex
	{
		DirectX::XMFLOAT3 position;
		DirectX::XMFLOAT2 uv;
		uint32_t source;  // Index of the source vertex that supplies every other attribute.
	};

	struct Mesh
	{
		std::vector<Vertex> vertices;
		std::vector<uint16_t> indices;
	};

	/** @brief A diffuse texture as row-major R8G8B8A8. */
	struct Texture
	{
		uint32_t width = 0;
		uint32_t height = 0;
		std::vector<uint8_t> texels;
		float alphaRef = 0.0f;  // Texels below this alpha are cut out.
		bool wrap = true;       // Repeats past its edge, or clamps to it.
	};

	/** @brief Keeps and widens the few cards that best match; empty when none do. */
	Mesh Simplify(const Mesh& clump, const Texture& texture);
}
