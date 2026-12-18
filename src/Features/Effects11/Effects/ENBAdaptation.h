#pragma once

#include "ExtendedEffect.h"

class ENBAdaptation : public EffectBase
{
public:
	virtual std::string GetName() const override { return "enbadaptation.fx"; }

	virtual void Execute() override;
	virtual void UpdateEffectVariables() override;

	/** @brief Releases the sun mask shader so it recompiles on the next frame it is needed. */
	void ClearShaderCache();

	/** @brief The adaptation texture the latest Execute wrote, or nullptr if it did not write one. */
	ID3D11ShaderResourceView* GetOutputSRV() const;

	/** @brief Marks whether the ORG FX runtime's Draw wrote the history, which Execute's output marks under D3D11. */
	void MarkHistoryValid(bool a_written) { graphHistory = a_written; }

	TextureManager::Texture textureCurrent;
	TextureManager::Texture textureSunMasked;

	/** @brief AdaptationSunMaskPS's constants (SunMaskConstants): the matrices are row-major, as the shader reads their rows. */
	struct alignas(16) SunMaskCB
	{
		Matrix CameraViewProj;
		Matrix CameraViewProjInverse;
		float4 SunDirection;
		float4 DynamicResolution;
		float4 MaskParams;
	};

	/** @brief The side of the sun mask's square texture, sampled from the downsampled frame's 256x256 mip. */
	static constexpr uint32_t kSunMaskSize = 256;

	/**
	 * @brief The sun mask's constants for this frame. The camera and resolution are always filled.
	 * @return Whether the [PROCEDURALSUN] disc is to be masked; when not, a_out's mask leaves every pixel as it is.
	 */
	bool SunMaskConstants(SunMaskCB& a_out) const;

protected:
	void CreateEffectTextures() override;

private:
	/** @brief Names of the adaptation ping-pong pair for this frame: (previous, output). */
	std::pair<const char*, const char*> GetTextureNames() const;

	/** @brief Compiles the sun mask shader and creates its constant buffer and sampler on first use. */
	bool EnsureSunMaskResources();
	/**
	 * @brief Replaces the [PROCEDURALSUN] disc with the surrounding sky in the image adaptation measures.
	 * @return The masked image, or a_source when masking is off or unavailable.
	 */
	ID3D11ShaderResourceView* MaskProceduralSun(ID3D11ShaderResourceView* a_source);

	ID3D11PixelShader* sunMaskPS = nullptr;
	bool sunMaskPSFailed = false;
	const char* outputTextureName = nullptr;  // literal from GetTextureNames, stable across the swap increment
	bool graphHistory = false;                // the ORG FX runtime's history holds a written value
	winrt::com_ptr<ID3D11Buffer> sunMaskCB;
	winrt::com_ptr<ID3D11SamplerState> sunMaskSampler;

	uint32_t idForceMinMax = 0xFFFFFFFF;
	uint32_t idAdaptTime = 0xFFFFFFFF;
	uint32_t idAdaptMin = 0xFFFFFFFF;
	uint32_t idAdaptMax = 0xFFFFFFFF;
	uint32_t idAdaptSens = 0xFFFFFFFF;
	bool idsCached = false;
};
