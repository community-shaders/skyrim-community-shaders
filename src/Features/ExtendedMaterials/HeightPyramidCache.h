#pragma once

#include <atomic>

#include "Buffer.h"

/**
 * @brief Conservative (min, max) height pyramids of parallax height textures for Extended
 * Materials, built once per texture and channel on the GPU and kept in one texture array that
 * Lighting draws read at t24.
 *
 * The parallax march and parallax shadows trace through these bounds (maximum mipmaps), so every
 * draw that binds the same height texture shares one build. A pyramid lives until its source view
 * is released (tracked through D3D private data) or it is evicted, least recently used first, when
 * the array is full. Slice 0 is a full-range pyramid that stands in for any texture without one,
 * which keeps the trace correct, only without empty-space skipping.
 *
 * Slice layout: features/Extended Materials/Shaders/ExtendedMaterials/ExtendedMaterialsHeightPyramidLayout.hlsli.
 */
class HeightPyramidCache
{
public:
	/// Array slices, slice 0 included; 48 KiB each.
	static constexpr uint32_t kSliceCount = 512;
	static constexpr uint16_t kFullRangeSlice = 0;
	/// Pixel shader texture register of the array.
	static constexpr uint32_t kTextureSlot = 24;

	/** @brief Creates the array, the build scratch and the build constant buffer, and fills slice 0. */
	void SetupResources();

	/** @brief Drops the compiled build shaders so they recompile on the next build. Built pyramids stay valid.
	 *  @note Any thread: the render thread applies it at its next Acquire. */
	void ClearShaderCache();

	/**
	 * @brief Returns the slice holding the pyramid of `channel` of `source`, building it now if needed.
	 * @param source Height texture view as the draw binds it; nullptr gives kFullRangeSlice.
	 * @param channel Channel holding height, 0-3.
	 * @return The slice, or kFullRangeSlice when the texture cannot have a pyramid.
	 * @note Render thread only: a build dispatches on the immediate context and restores the
	 * compute state it touches.
	 */
	uint16_t Acquire(ID3D11ShaderResourceView* source, uint32_t channel);

	/** @brief Binds the array to the pixel shader at kTextureSlot. */
	void Bind(ID3D11DeviceContext* context) const;

	/**
	 * @brief The array's view, as Bind binds it. Null when it could not be created.
	 * @note Drawcall Limit Fix's Lighting draws read it at kTextureSlot as a frame texture (Integrations/ExtendedMaterials).
	 */
	ID3D11ShaderResourceView* SRV() const;

	/**
	 * @brief True when pyramids can be built; false leaves every texture on kFullRangeSlice.
	 * Native mode builds none: its emulated context runs no dispatches, so only slice 0, uploaded at setup, holds data.
	 */
	bool CanBuild() const;

	struct Registry;

private:
	struct alignas(16) BuildCB
	{
		uint32_t Channel;
		uint32_t Level;
		uint32_t Slice;
		uint32_t Pad;
	};
	STATIC_ASSERT_ALIGNAS_16(BuildCB);

	/** @brief Compiles the three build passes once; false when any failed. */
	bool EnsureShaders();
	/** @brief Attaches the release watcher to `source`; false when D3D refused it. */
	bool WatchRelease(ID3D11ShaderResourceView* source);
	/** @brief Runs the three build passes for `source` into `slice`. */
	void Build(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, uint32_t channel, uint16_t slice);

	std::shared_ptr<Registry> registry;
	std::unique_ptr<Texture2D> pyramids;
	std::unique_ptr<Texture2D> scratch;
	std::unique_ptr<ConstantBuffer> buildCB;
	winrt::com_ptr<ID3D11ComputeShader> passCS[3];
	bool shadersFailed = false;
	std::atomic<bool> clearRequested = false;
};
