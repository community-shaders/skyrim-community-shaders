#pragma once

#include <atomic>
#include <d3d11.h>
#include <future>
#include <memory>

#include "Buffer.h"

/**
 * @brief BC3-encodes a scratch tile on the GPU (TerrainVTCompress.cs.hlsl) into an R32G32B32A32_UINT texture,
 * one texel per block, and copies it into the BC3 pool.
 */
class TerrainVTCompress
{
public:
	static constexpr uint32_t kTileTexels = 144;          ///< Scratch tile side, texels.
	static constexpr uint32_t kBlocks = kTileTexels / 4;  ///< Blocks per tile side.
	static constexpr uint32_t kSlices = 4;                ///< Albedo, normal + gloss, RMAOS, height.

	/** @brief Creates the block texture and its UAV; leaves Ready() false on failure. */
	void SetupResources();

	/** @brief Releases the compiled shader and starts compiling it again in the background. */
	void ClearShaderCache();

	/** @brief True when the block texture or the compute shader could not be created; a compile failure shows
	 *  once Poll() has seen it. Any thread. */
	bool Failed() const { return failed; }

	/** @brief Render thread: true once the shader is ready; publishes a compile failure to Failed(). */
	bool Poll();

	/** @brief Encodes the 144^2 x kSlices scratch tile into pool tile (tileX, tileY); false, copying nothing, until the shader is ready. */
	bool Compress(ID3D11ShaderResourceView* scratch, ID3D11Texture2D* pool, uint32_t tileX, uint32_t tileY);

private:
	void StartCompile();

	std::unique_ptr<Texture2D> blocks;
	/// Owned by the render thread; compile workers read only `failed`.
	std::shared_future<ID3D11DeviceChild*> shader;
	std::atomic<bool> failed = false;
};
