#pragma once

#include "Buffer.h"
#include "PostProcessFeature.h"
#include "Utils/Setting.h"

struct LensFlare : public PostProcessFeature
{
	/** @brief Binds the settings the ORG chain declares on. */
	LensFlare();

	bool outputReady = false;
	virtual inline std::string GetType() const override { return "Lens Flare"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.lens_flare.name", "Lens Flare"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.lens_flare.description", "Screen-space lens flare with ghosts and halo. Supports FFT bokeh convolution for physically-shaped ghosts."); }
	virtual bool WritesToMainTexture() const override { return false; }

	/// Get the half-resolution ghosts and halo; Composite applies the final mix.
	TextureInfo GetGhostHaloOutput() const;

	static constexpr int NUM_GHOSTS = 8;
	static constexpr uint FFT_MIN = 128;
	static constexpr uint FFT_MAX = 1024;
	static constexpr int MAX_KERNEL_GROUPS = 8;

	enum class GhostMode : int
	{
		Fast = 0,     // Original procedural radial scaling
		Quality = 1,  // FFT convolution with bokeh shape (single kernel)
		Ultra = 2,    // FFT convolution with per-ghost kernel sizes
	};

	struct GhostSettings
	{
		std::array<float, 4> Color = { 1.f, 1.f, 1.f, 1.f };
		float Scale = 1.f;
		bool Enabled = true;
		float KernelScale = 1.0f;  // Multiplier on global KernelScale (Ultra mode only)
	};

	struct Settings
	{
		float Intensity = 0.25f;
		float ThresholdEV = 3.0f;  // Neutral-equivalent EV100; exp2(EV100 - 3) thresholds the RGB average before exposure.
		float ThresholdRange = 1.0f;
		float GhostStrength = 0.3f;
		float GhostChromaShift = 0.015f;
		CS::Setting<int> GhostModeInt = 1;  // 0 = Fast, 1 = Quality, 2 = Ultra
		CS::Setting<int> FFTResolution = 512;
		float KernelScale = 0.1f;      // Fraction of FFT resolution for bokeh kernel size
		float FStop = 14.3f;           // F-number for procedural aperture (e.g. F2.8)
		int ApertureBlades = 6;        // Number of aperture blades (3-10)
		float ApertureRotation = 0.f;  // Aperture rotation in degrees
		float HaloStrength = 0.2f;
		float HaloRadius = 0.5f;
		float HaloWidth = 0.5f;
		float HaloCompression = 0.65f;
		float HaloChromaShift = 0.015f;
		std::array<float, 3> Tint = { 1.0f, 0.85f, 0.7f };
		bool GLocalMask = true;
		uint8_t pad[3]{};
		std::array<GhostSettings, NUM_GHOSTS> Ghosts = { {
			{ { { 1.0f, 0.8f, 0.4f, 1.0f } }, -1.5f, true, 1.0f },
			{ { { 1.0f, 1.0f, 0.6f, 1.0f } }, 2.5f, true, 1.0f },
			{ { { 0.8f, 0.8f, 1.0f, 1.0f } }, -5.0f, true, 1.0f },
			{ { { 0.5f, 1.0f, 0.4f, 1.0f } }, 10.0f, true, 1.0f },
			{ { { 0.5f, 0.8f, 1.0f, 1.0f } }, 0.7f, true, 1.0f },
			{ { { 0.9f, 1.0f, 0.8f, 1.0f } }, -0.4f, true, 1.0f },
			{ { { 1.0f, 0.8f, 0.4f, 1.0f } }, -0.2f, true, 1.0f },
			{ { { 0.9f, 0.7f, 0.7f, 1.0f } }, -0.1f, true, 1.0f },
		} };
	} settings;

	struct alignas(16) LensFlareCB
	{
		// Per-pass dimensions (set before each dispatch)
		float OutputWidth;
		float OutputHeight;
		float InputWidth;
		float InputHeight;

		// Threshold params
		float ThresholdLevel;
		float ThresholdRange;
		float GhostStrength;
		float GhostChromaShift;

		// Halo params
		float HaloStrength;
		float HaloRadius;
		float HaloWidth;
		float HaloCompression;

		float HaloChromaShift;
		float Intensity;
		uint FFTResolution;
		int GLocalMask;

		float Tint[3];
		float KernelScale;

		float AspectRatio;
		int ApertureBlades;
		float ApertureRotation;  // radians
		float PadScale;          // 1.0 - maxKernelScale, for zero-padding

		uint ActiveGhostMask;  // bitmask of enabled ghosts for current pass
		float ApertureSize;    // 1.0 / FStop
		uint DisableThreshold;
		float pad0{};

		// Ghost colors as float4[8] = 128 bytes, matches HLSL float4 array
		float GhostColors[NUM_GHOSTS * 4];
		// Ghost scales packed as 2 × float4 = 32 bytes, matches HLSL float4[2]
		float GhostScalesPacked[8];
		// Per-ghost kernel scales packed as 2 × float4 (Ultra mode)
		float GhostKernelScalesPacked[8];
	};

	struct DebugSettings
	{
		int blurIterations = 1;
		bool disableThreshold = false;
		bool disableGhosts = false;
		bool disableBlur = false;
		uint8_t pad[3]{};
	} debugsettings;

	/** @brief Ghosts that share one bokeh kernel in the FFT convolution: its kernel scale and their bits. */
	struct KernelGroup
	{
		float kernelScale;
		uint32_t ghostMask;
	};

	/** @brief The FFT size a setting asks for: a power of two in [FFT_MIN, FFT_MAX]. */
	static uint NormaliseFFTResolution(int a_resolution);

	/**
	 * @brief The constants every pass starts from, for an input of a_width x a_height (both paths). FFTResolution is the
	 * size the settings ask for; the per-pass sizes are left zero.
	 */
	LensFlareCB BuildConstants(uint a_width, uint a_height) const;

	/**
	 * @brief The FFT convolution's kernel groups (both paths): one per distinct ghost kernel scale in Ultra mode, at most
	 * MAX_KERNEL_GROUPS; otherwise one with the global kernel scale and a_activeGhostMask.
	 */
	std::vector<KernelGroup> KernelGroups(uint32_t a_activeGhostMask) const;

	eastl::unique_ptr<ConstantBuffer> lensFlareCB = nullptr;

	eastl::unique_ptr<Texture2D> texThreshold = nullptr;  // half resolution
	eastl::unique_ptr<Texture2D> texGhostHalo = nullptr;  // half resolution
	eastl::unique_ptr<Texture2D> texBlurTemp = nullptr;   // quarter resolution

	// FFT ghost pipeline textures
	eastl::unique_ptr<Texture2D> texFFT[2] = {};          // RG32F ping-pong (N×N)
	eastl::unique_ptr<Texture2D> texSceneFFT = nullptr;   // RG32F cached scene FFT (N×N)
	eastl::unique_ptr<Texture2D> texFFTResult = nullptr;  // RGBA16F FFT convolution result (N×N)

	winrt::com_ptr<ID3D11SamplerState> colorSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> borderSampler = nullptr;

	// Original pipeline shaders
	winrt::com_ptr<ID3D11ComputeShader> thresholdCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> ghostHaloCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> blurDownCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> blurUpCS = nullptr;

	// FFT ghost pipeline shaders (self-contained in lensflare_fft.cs.hlsl)
	static constexpr uint FFT_VARIANT_COUNT = 4;
	std::array<winrt::com_ptr<ID3D11ComputeShader>, FFT_VARIANT_COUNT> fftRowCS = {};
	std::array<winrt::com_ptr<ID3D11ComputeShader>, FFT_VARIANT_COUNT> fftColCS = {};
	std::array<winrt::com_ptr<ID3D11ComputeShader>, FFT_VARIANT_COUNT> fftRowInvCS = {};
	std::array<winrt::com_ptr<ID3D11ComputeShader>, FFT_VARIANT_COUNT> fftColInvCS = {};
	winrt::com_ptr<ID3D11ComputeShader> fftMultiplyCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> bokehPrepareCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> fftThresholdCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> fftGhostComposeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> fftGhostComposeFirstCS = nullptr;

	uint currentFFTResolution = 256;
	bool bokehFFTDirty = true;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void ReleaseIdleResources() override;
	void CompileComputeShaders();
	void CreateFFTTextures(uint resolution);
	/** @brief Creates the working textures on first use; false while creation is failing. */
	bool EnsureTextures();
	void ReleaseTextures();
	uint32_t idleFrames = 0;
	uint32_t textureFailFrame = 0u - kTextureRetryFrames;
	static constexpr uint32_t kIdleReleaseFrames = 600;
	static constexpr uint32_t kTextureRetryFrames = 300;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void Draw(TextureInfo&) override;

private:
	struct BokehFFTCache
	{
		eastl::unique_ptr<Texture2D> texture = nullptr;
		float kernelScale = 0.f;
		float apertureSize = 0.f;
		float apertureRotation = 0.f;
		int apertureBlades = 0;
		bool valid = false;
	};
	std::array<BokehFFTCache, MAX_KERNEL_GROUPS> bokehFFTCache = {};

	bool FFTShadersReady(uint resolution) const;
	void DispatchFFT(ID3D11ComputeShader* shader, Texture2D* input, Texture2D* output, uint resolution);
	void DrawFast(TextureInfo& inout_tex, LensFlareCB& data);
	void DrawQuality(TextureInfo& inout_tex, LensFlareCB& data);
	void PrepareBokehFFT(BokehFFTCache& cache, const LensFlareCB& data);
};

inline PostProcessFeature::TextureInfo LensFlare::GetGhostHaloOutput() const { return outputReady ? TextureInfo{ texGhostHalo->resource.get(), texGhostHalo->srv.get() } : TextureInfo{}; }
