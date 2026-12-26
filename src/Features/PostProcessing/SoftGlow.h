#pragma once

#include "PostProcessFeature.h"

#include "Buffer.h"
#include "SoftGlowKernel.h"

/// Lens diffusion: spreads part of the scene's light over several blur sizes. Composite
/// removes that same light from where it came from, so the picture keeps its brightness.
struct SoftGlow : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Soft Glow"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.soft_glow.name", "Soft Glow"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.soft_glow.description", "A soft, dreamy glow over the picture, like a diffusion filter on a camera lens. It spreads light out of the bright areas instead of adding more."); }
	virtual bool DisableInMainLoadingMenu() const override { return true; }
	virtual bool WritesToMainTexture() const override { return false; }

	struct Settings
	{
		float Strength = 0.2f;
		float Spread = 0.55f;
		float BrightsOnly = 0.35f;
		float ShadowLift = 0.05f;
		float Tint = 0.1f;
	} settings;

	struct alignas(16) SoftGlowCB
	{
		float BrightsOnly;
		float ManualExposure;
		float UpsampleScale;
		float pad;
	};
	std::unique_ptr<ConstantBuffer> softGlowCB = nullptr;

	/** @brief Whether the settings change the picture; at zero Strength neither this pass nor Composite does any work. */
	bool HasEffect() const { return enabled && settings.Strength > 0.0f; }

	/** @brief The finished glow at half resolution, or empty when it was not drawn this frame. */
	TextureInfo GetOutput() const { return outputReady ? TextureInfo{ texGlow->resource.get(), mipSRVs[0].get() } : TextureInfo{}; }

	/** @brief Exposure standing in for the meter when Auto Exposure is off: Local Exposure's manual value, else 1. */
	float GetManualExposure() const;

	ID3D11SamplerState* GetSampler() const { return linearSampler.get(); }

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;

	virtual void Draw(TextureInfo&) override;

private:
	void DrawPresets();
	void CompileRasterShaders();
	/** @brief Creates the mip chain on first use; false while creation is failing. */
	bool EnsureTextures();
	void ReleaseTextures();
	/** @brief Frees the textures after a while without effect; the next draw rebuilds them. */
	void ReleaseIdleResources();

	static constexpr uint32_t kIdleReleaseFrames = 600;
	static constexpr uint32_t kTextureRetryFrames = 300;
	uint32_t idleFrames = 0;
	uint32_t textureFailFrame = 0u - kTextureRetryFrames;
	bool outputReady = false;

	std::unique_ptr<Texture2D> texGlow = nullptr;
	uint mipCount = 0;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, SoftGlowKernel::kMips> mipSRVs;
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, SoftGlowKernel::kMips> mipRTVs;

	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;
	/// Upsample accumulation: out = pixel shader + destination * blend factor.
	winrt::com_ptr<ID3D11BlendState> accumulateBlend = nullptr;

	winrt::com_ptr<ID3D11PixelShader> sourcePS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> sourceMeteredPS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> downsamplePS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> upsamplePS = nullptr;
};
