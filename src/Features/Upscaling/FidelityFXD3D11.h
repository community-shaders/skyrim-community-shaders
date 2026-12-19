#pragma once

#include <cstdint>
#include <d3d11.h>

/**
 * @brief FSR on the system D3D11 runtime (CS_NATIVE_D3D11=1), through the FidelityFX SDK's D3D11 backend on the game's immediate
 * context. The other modes run FSR through Streamline's sl.fsr, which has no D3D11 backend; the dispatch here takes the same
 * inputs and options as sl.fsr's (no reactive or transparency masks, auto exposure, HDR colour, the frame's pre-exposure), so the
 * two paths can be compared. Render thread.
 */
namespace FidelityFXD3D11
{
	/** @brief Whether FSR can run: system D3D11 with the game's device made. */
	bool Available();

	/** @brief One FSR dispatch's inputs. Sizes in pixels; the jitter is the projection's, in pixels, as the other upscalers take it. */
	struct Dispatch
	{
		ID3D11Resource* colorIn = nullptr;
		ID3D11Resource* colorOut = nullptr;
		ID3D11Resource* depth = nullptr;
		ID3D11Resource* motionVectors = nullptr;
		std::uint32_t renderWidth = 0, renderHeight = 0;
		std::uint32_t outputWidth = 0, outputHeight = 0;
		float sharpness = 0.0f;
		float jitterX = 0.0f, jitterY = 0.0f;
		float preExposure = 1.0f;
		float cameraNear = 0.0f, cameraFar = 0.0f;
		float verticalFov = 0.0f;
		bool reset = false;
	};

	/**
	 * @brief Upscales a_dispatch.colorIn into a_dispatch.colorOut. The context is made on first use and again when the output size
	 * changes. False, logged once, when the context cannot be made or the dispatch fails.
	 */
	bool Upscale(const Dispatch& a_dispatch);

	/** @brief Destroys the context and frees its memory, for a device change or shutdown. */
	void Destroy();
}
