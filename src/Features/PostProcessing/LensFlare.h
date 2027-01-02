#pragma once

#include "PostProcessFeature.h"
#include "Utils/Setting.h"

struct LensFlare : public PostProcessFeature
{
	LensFlare();

	virtual inline std::string GetType() const override { return "Lens Flare"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.lens_flare.name", "Lens Flare"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.lens_flare.description", "Screen-space lens flare with ghosts and halo. Supports FFT bokeh convolution for physically-shaped ghosts."); }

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
	static_assert(sizeof(LensFlareCB) == 304 && offsetof(LensFlareCB, GhostKernelScalesPacked) == 272, "LensFlare/lensflare_constants.hlsli has this layout");

	struct DebugSettings
	{
		int blurIterations = 1;
		bool disableThreshold = false;
		bool disableGhosts = false;
		bool disableBlur = false;
		uint8_t pad[3]{};
	} debugsettings;

	/** @brief Ghosts that share one bokeh kernel in the FFT convolution. */
	struct KernelGroup
	{
		float kernelScale;
		uint32_t ghostMask;
	};

	/** @brief Clamped to [FFT_MIN, FFT_MAX] and rounded up to a power of two. */
	static uint NormaliseFFTResolution(int a_resolution);

	/** @brief The constants every pass starts from, for an input of this size and a build for a_mode. The passes set their own sizes. */
	LensFlareCB BuildConstants(uint a_width, uint a_height, GhostMode a_mode) const;

	/** @brief One group per distinct ghost kernel scale in Ultra mode, at most MAX_KERNEL_GROUPS. Otherwise one with the global scale. */
	std::vector<KernelGroup> KernelGroups(uint32_t a_activeGhostMask, GhostMode a_mode) const;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
};
