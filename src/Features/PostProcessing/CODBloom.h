#pragma once

#include "PostProcessFeature.h"

#include "Buffer.h"

struct CODBloom : public PostProcessFeature
{
	bool outputReady = false;
	virtual inline std::string GetType() const override { return "COD Bloom"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.codbloom.name", "COD Bloom"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.codbloom.description", "Bloom effect used in Call of Duty: Advanced Warfare. Expect HDR linear RGB inputs."); }
	virtual bool WritesToMainTexture() const override { return false; }

	/// Get mip 1 of the accumulated bloom; Composite performs the final upsample.
	TextureInfo GetBloomOutput() const { return outputReady ? TextureInfo{ texBloom->resource.get(), texBloomMipSRVs[1].get() } : TextureInfo{}; }

	constexpr static size_t s_BloomMips = 9;

	struct Settings
	{
		// bloom & lens
		float Threshold = 0.f;  // Scene EV100: 0 EV100 = 0.125 cd/m^2, K = 12.5, before exposure.
		float UpsampleRadius = 5.f;
		float BlendFactor = .01f;
		std::array<float, s_BloomMips - 1> MipBlendFactor = { 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 0.f };
	} settings;

	struct alignas(16) BloomCB
	{
		// threshold
		float Threshold;
		// upsample
		float UpsampleRadius;
		float UpsampleMult;  // in composite: bloom mult
		float CurrentMipMult;
	};
	std::unique_ptr<ConstantBuffer> bloomCB = nullptr;

	winrt::com_ptr<ID3D11SamplerState> colorSampler = nullptr;

	/** @brief Creates the mip chain on first use; false while creation is failing. */
	bool EnsureTextures();
	void ReleaseTextures();
	uint32_t idleFrames = 0;
	uint32_t textureFailFrame = 0u - kTextureRetryFrames;
	static constexpr uint32_t kIdleReleaseFrames = 600;
	static constexpr uint32_t kTextureRetryFrames = 300;

	std::unique_ptr<Texture2D> texBloom = nullptr;
	uint mipCount = s_BloomMips;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, s_BloomMips> texBloomMipSRVs = { nullptr };
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, s_BloomMips> texBloomMipRTVs = { nullptr };

	/// Blend state for the upsample-accumulate passes: PS emits the scaled
	/// upsample contribution, ROP adds it to the destination mip multiplied by
	/// CurrentMipMult (SrcBlend = ONE, DestBlend = BLEND_FACTOR).
	winrt::com_ptr<ID3D11BlendState> upsampleBlendState = nullptr;

	winrt::com_ptr<ID3D11PixelShader> thresholdPS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> downsamplePS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> downsampleFirstMipPS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> upsamplePS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> compositePS = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void ReleaseIdleResources() override;
	void CompileRasterShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void Draw(TextureInfo&) override;
};
