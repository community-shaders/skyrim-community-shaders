#pragma once

// Physical Glare — Community Shaders / Post Processing
// Author: Jiaye, 2026
//
// Physically-based glare via FFT convolution with a wavelength-dependent
// point spread function (PSF).  Supports dual aperture modes (eye/lens)
// with chromatic dispersion, wavefront aberrations, and anatomical /
// mechanical optical features.
//
// Core pipeline inspired by:
//   [1] Delavennat, J. (2021). Physically-based Real-time Glare.
//       Master's thesis (LIU-ITN-TEK-A--21/068-SE), Linköping University.
//       https://www.diva-portal.org/smash/record.jsf?pid=diva2:1629565
//   [2] Ritschel, T., Eisemann, E., Ha, I., Kim, J. D. K., & Seidel, H.-P.
//       (2009). Temporal Glare: Real-Time Dynamic Simulation of the
//       Scattering in the Human Eye. Computer Graphics Forum 28(2), 183-192.
//
// Extensions beyond [1] and [2]:
//   - Dual aperture mode: camera lens (N-polygon) and anatomical eye (pupil)
//   - Seidel spherical aberration (r^4 wavefront error)
//   - Tear film phase harmonics with temporal animation
//   - Crystalline lens suture lines (Y-pattern phase modulation)
//   - Fiber cell starburst (radial phase grating)
//   - Lens-mode features: dust particles, blade roughness, surface scratches
//   - CIE 1931 spectral weighting with AP1/ACEScg wide-gamut support
//   - Energy-conserving composite (bright subtraction + glare redistribution)
//   - Catmull-Rom bicubic upsampling from FFT resolution
//   - Configurable zero-padding ratio for wrap-around control

#include "PostProcessFeature.h"
#include "Utils/Setting.h"

struct PhysicalGlare : public PostProcessFeature
{
	PhysicalGlare();

	virtual inline std::string GetType() const override { return "Physical Glare"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.physical_glare.name", "Physical Glare"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.physical_glare.description", "Physically based glare from aperture diffraction and ocular scattering. FFT convolution with a wavelength-dependent PSF, dual eye/lens modes, wavefront aberrations, and wide-gamut chromatic dispersion."); }
	virtual bool IsExperimental() const override { return true; }

	static constexpr uint FFT_MIN = 128;
	static constexpr uint FFT_MAX = 1024;

	struct Settings
	{
		// --- Core ---
		float ThresholdEV = 8.0f;  // Neutral-equivalent EV100; exp2(EV100 - 3) is applied per RGB channel before exposure.
		float Intensity = 0.1f;
		CS::Setting<int> ApertureMode = 0;  // 0 = Lens (N-polygon), 1 = Pupil (circle)
		int ApertureBlades = 6;
		float ApertureRotation = 0.f;
		float ScatterStrength = 1.f;
		float AdaptSpeed = 3.f;
		CS::Setting<int> FFTResolution = 1024;
		float FresnelExponent = 0.f;
		float ChromaticSpread = 1.f;
		float FStop = 2.8f;               // F-number (e.g. F2.8). ApertureSize = 1.0 / FStop.
		float SphericalAberration = 0.f;  // Seidel r^4 wavefront error from lens curvature
		float KernelScale = 1.0f;         // Scale of the convolution kernel (0.01-1.0). Smaller = more concentrated glare.

		// --- PSF shaping ---
		float PSFSharpness = 0.49f;    // pow() exponent (paper Table 3.9: 0.45). Higher = concentrated.
		float PSFNoiseFloor = 0.001f;  // noise floor (paper: 0.001). Higher = cleaner wings.
		float PaddingRatio = 0.25f;    // Zero-padding per side. 0.25=paper(50% effective), 0.1=80%, 0=100%.

		// --- Eye mode ---
		bool EnableEyelashes = true;
		int EyelashCount = 40;
		float EyelashLength = 0.4f;
		float EyelashCurvature = 0.3f;
		int ParticleCount = 200;
		float ParticleSize = 1.5f;
		int GratingCount = 200;
		float GratingStrength = 0.5f;
		float TearFilmStrength = 0.78f;
		float TearFilmSpeed = 2.f;
		int TearFilmComplexity = 8;
		int SutureBranches = 3;
		float SutureStrength = 0.5f;
		float SutureWidth = 2.f;
		int StarburstCount = 48;
		float StarburstStrength = 0.8f;
		float StarburstIrregularity = 0.3f;

		// --- Lens mode ---
		int DustCount = 295;
		float DustSize = 2.4f;
		int BladeRoughnessFreq = 20;
		float BladeRoughnessAmp = 0.3f;
		int ScratchCount = 4;
		float ScratchOpacity = 0.31f;
		float ScratchLength = 0.79f;
		float ScratchWidth = 2.f;
	} settings;

	struct alignas(16) GlareCB
	{
		// --- Row 0: Core controls ---
		float Threshold;
		float Intensity;
		float ScatterStrength;
		uint ApertureMode;

		// --- Row 1: Geometry + temporal ---
		int ApertureBlades;
		float ApertureRotation;
		float AdaptSpeed;
		float DeltaTime;

		// --- Row 2: Resolution + padding ---
		uint FFTResolution;
		float PaddingRatio;
		float ScreenWidth;
		float ScreenHeight;

		// --- Row 3: Optical ---
		uint Padding;
		float FresnelExponent;
		float ChromaticSpread;
		float ApertureSize;

		// --- Row 4: PSF shaping + eyelash UV bending ---
		float PSFSharpness;
		float PSFNoiseFloor;
		uint EnableEyelashes;
		float EyelashCurvature;

		// --- (threshold/psf/fft/multiply/composite read up to here) ---

		// --- Row 5: Eye - eyelash geometry + scatter particles ---

		uint EyelashCount;
		float EyelashLength;
		uint ParticleCount;
		float ParticleSize;

		// --- Row 6: Eye - gratings + tear film ---
		uint GratingCount;
		float GratingStrength;
		float TearFilmStrength;
		float TearFilmSpeed;

		// --- Row 7: Eye - tear film cont. + sutures ---
		uint TearFilmComplexity;
		float TearFilmTime;
		uint SutureBranches;
		float SutureStrength;

		// --- Row 8: Eye - suture width + starburst ---
		float SutureWidth;
		uint StarburstCount;
		float StarburstStrength;
		float StarburstIrregularity;

		// --- Row 9: Lens - dust + blade roughness ---
		uint DustCount;
		float DustSize;
		uint BladeRoughnessFreq;
		float BladeRoughnessAmp;

		// --- Row 10: Lens - scratches ---
		uint ScratchCount;
		float ScratchOpacity;
		float ScratchLength;
		float ScratchWidth;

		// --- Row 11: Additional optics ---
		float SphericalAberration;
		uint UseAP1;
		float KernelScale;
		float _pad11;
	};
	static_assert(sizeof(GlareCB) == 192 && offsetof(GlareCB, KernelScale) == 184, "PhysicalGlare/glare.hlsli's GlareConstants has this layout");

	float tearFilmTimeAccum = 0.f;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;

	/// Saved settings with the lens aperture (F-stop, blades, rotation) replaced
	/// by the Cinematic Camera values while it is active and Lens mode is
	/// selected. Pupil/Eye mode keeps its own aperture model.
	[[nodiscard]] Settings GetEffectiveSettings() const;

	/** @brief The FFT size a setting asks for: clamped to [FFT_MIN, FFT_MAX] and rounded up to a power of two. */
	[[nodiscard]] static uint NormaliseFFTResolution(int a_resolution);

	/** @brief a_width x a_height is the output's size. */
	[[nodiscard]] GlareCB BuildConstants(const Settings& a_effective, float a_deltaTime, uint a_resolution, float a_width, float a_height) const;
};
