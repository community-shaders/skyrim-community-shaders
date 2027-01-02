#include "PhysicalGlare.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"

#include "Features/LinearLighting.h"
#include "Features/PostProcessing.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugView.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	PhysicalGlare::Settings,
	ThresholdEV,
	Intensity,
	ApertureMode,
	ApertureBlades,
	ApertureRotation,
	ScatterStrength,
	AdaptSpeed,
	FFTResolution,
	FresnelExponent,
	ChromaticSpread,
	FStop,
	SphericalAberration,
	KernelScale,
	PSFSharpness,
	PSFNoiseFloor,
	PaddingRatio,
	EnableEyelashes,
	EyelashCount,
	EyelashLength,
	EyelashCurvature,
	ParticleCount,
	ParticleSize,
	GratingCount,
	GratingStrength,
	TearFilmStrength,
	TearFilmSpeed,
	TearFilmComplexity,
	SutureBranches,
	SutureStrength,
	SutureWidth,
	StarburstCount,
	StarburstStrength,
	StarburstIrregularity,
	DustCount,
	DustSize,
	BladeRoughnessFreq,
	BladeRoughnessAmp,
	ScratchCount,
	ScratchOpacity,
	ScratchLength,
	ScratchWidth)

PhysicalGlare::PhysicalGlare()
{
	CS_BIND_SETTINGS("PostProcessing.PhysicalGlare", settings, FFTResolution, ApertureMode);
}

void PhysicalGlare::DrawSettings()
{
	ImGui::SliderFloat(T("feature.post_processing.physical_glare.threshold", "Threshold (Neutral EV100)"), &settings.ThresholdEV, -7.f, 23.f, "%+.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_glare.per_channel_brightness_threshold_for_glare_extraction_in", "Threshold applied separately to each RGB channel before exposure. EV100 denotes equivalent neutral luminance on the Physical Sky / Linear Lighting scale: 0 EV100 = RGB 0.125 = 0.125 cd/m2 for neutral gray (K = 12.5). Colored pixels are not thresholded by luminance."));

	ImGui::SliderFloat(T("feature.post_processing.physical_glare.intensity", "Intensity"), &settings.Intensity, 0.f, 2.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_glare.overall_glare_intensity", "Overall glare intensity."));

	ImGui::SliderFloat(T("feature.post_processing.physical_glare.adapt_speed", "Adapt Speed"), &settings.AdaptSpeed, 0.5f, 10.f, "%.1f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_glare.how_fast_the_glare_adapts_to_brightness_changes", "How fast the glare adapts to brightness changes."));

	ImGui::SeparatorText(T("feature.post_processing.physical_glare.section_aperture", "Aperture"));
	{
		const char* modeNames[] = {
			T("feature.post_processing.physical_glare.aperture_mode_lens", "Lens (N-polygon)"),
			T("feature.post_processing.physical_glare.aperture_mode_pupil", "Pupil (Circle)")
		};
		Util::Combo(T("feature.post_processing.physical_glare.aperture_mode", "Aperture Mode"), settings.ApertureMode, modeNames, 2);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.lens_camera_lens_polygon_starburst_pupil_circular_human", "Lens: camera lens polygon starburst. Pupil: circular human eye aperture."));
	}

	if (settings.ApertureMode == 0) {
		const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;

		int apertureBlades = settings.ApertureBlades;
		if (cam)
			apertureBlades = cam->ApertureBladeCount;
		float fStop = settings.FStop;
		if (cam)
			fStop = cam->FNumber;

		if (cam)
			DrawCameraControlledNote();
		ImGui::BeginDisabled(cam != nullptr);
		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.ApertureBlades, 1.0f);
			ImGui::SliderInt(T("feature.post_processing.physical_glare.aperture_blades", "Aperture Blades"), &apertureBlades, 3, 10);
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.number_of_aperture_blades_controls_starburst_pattern", "Number of aperture blades. Controls starburst pattern."));

		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.FStop, 1.0f);
			ImGui::SliderFloat(T("feature.post_processing.physical_glare.f_stop", "F-Stop"), &fStop, 1.0f, 22.0f, "F%.1f");
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.aperture_f_number_e_g_f2_8_smaller", "Aperture f-number (e.g. F2.8). Smaller = larger aperture = wider diffraction spikes.\nPhysically: aperture radius = 1 / f-number."));
		ImGui::EndDisabled();

		if (!cam && !SceneWidgetInterceptor::IsArmed()) {
			settings.ApertureBlades = apertureBlades;
			settings.FStop = fStop;
		}
	}

	{
		const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
		const bool camLens = cam && settings.ApertureMode == 0;
		float apertureRotation = settings.ApertureRotation;
		if (camLens)
			apertureRotation = cam->ApertureBladeRotationDeg;

		ImGui::BeginDisabled(camLens);
		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.ApertureRotation, 1.0f);
			ImGui::SliderFloat(T("feature.post_processing.physical_glare.aperture_rotation", "Aperture Rotation"), &apertureRotation, -180.f, 180.f, "%.1f deg");
		}
		ImGui::EndDisabled();
		if (!camLens && !SceneWidgetInterceptor::IsArmed())
			settings.ApertureRotation = apertureRotation;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.rotation_angle_of_the_aperture", "Rotation angle of the aperture."));
	}

	if (settings.ApertureMode == 0) {
		ImGui::SeparatorText(T("feature.post_processing.physical_glare.section_lens_imperfections", "Lens Imperfections"));
		ImGui::SliderFloat(T("feature.post_processing.physical_glare.spherical_aberration", "Spherical Aberration"), &settings.SphericalAberration, 0.f, 100.f, "%.1f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				T("feature.post_processing.physical_glare.seidel_spherical_aberration_r_4_wavefront_error_models",
					"Seidel spherical aberration (r^4 wavefront error).\n"
					"Models lens curvature: outer rays focus at a different point\n"
					"than central rays, producing concentric ring structure in the\n"
					"PSF and softer glare edges. Physical range: 0-50."));

		ImGui::SliderInt(T("feature.post_processing.physical_glare.dust_count", "Dust Count"), &settings.DustCount, 0, 500);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.dust_particles_on_lens_element_surfaces_produces_scattered", "Dust particles on lens element surfaces.\nProduces scattered haze via Babinet's principle."));

		if (settings.DustCount > 0) {
			ImGui::SliderFloat(T("feature.post_processing.physical_glare.dust_size", "Dust Size"), &settings.DustSize, 0.5f, 5.f, "%.1f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.radius_of_each_dust_particle_in_pixels", "Radius of each dust particle in pixels."));
		}

		ImGui::SliderFloat(T("feature.post_processing.physical_glare.blade_roughness", "Blade Roughness"), &settings.BladeRoughnessAmp, 0.f, 2.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.micro_serrations_on_aperture_blade_edges_manufacturing_imperfections", "Micro-serrations on aperture blade edges (manufacturing imperfections).\nMakes star spikes slightly fuzzy/irregular. 0 = perfect edges."));

		if (settings.BladeRoughnessAmp > 0.f) {
			ImGui::SliderInt(T("feature.post_processing.physical_glare.roughness_frequency", "Roughness Frequency"), &settings.BladeRoughnessFreq, 5, 100);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.number_of_bumps_per_blade_edge_higher_finer", "Number of bumps per blade edge. Higher = finer serrations."));
		}

		ImGui::SliderInt(T("feature.post_processing.physical_glare.scratch_count", "Scratch Count"), &settings.ScratchCount, 0, 20);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.linear_scratches_on_lens_element_surfaces_each_scratch", "Linear scratches on lens element surfaces.\nEach scratch produces a perpendicular streak in the glare."));

		if (settings.ScratchCount > 0) {
			ImGui::SliderFloat(T("feature.post_processing.physical_glare.scratch_opacity", "Scratch Opacity"), &settings.ScratchOpacity, 0.f, 1.f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.how_opaque_each_scratch_is_higher_more_visible", "How opaque each scratch is. Higher = more visible streaks."));

			ImGui::SliderFloat(T("feature.post_processing.physical_glare.scratch_length", "Scratch Length"), &settings.ScratchLength, 0.2f, 1.5f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.length_of_scratches_relative_to_aperture_size", "Length of scratches relative to aperture size."));

			ImGui::SliderFloat(T("feature.post_processing.physical_glare.scratch_width", "Scratch Width"), &settings.ScratchWidth, 0.5f, 4.f, "%.1f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.pixel_width_of_each_scratch", "Pixel width of each scratch."));
		}
	}

	if (settings.ApertureMode == 1) {
		ImGui::SeparatorText(T("feature.post_processing.physical_glare.section_eye_scattering", "Eye Scattering"));
		ImGui::SliderFloat(T("feature.post_processing.physical_glare.scatter_strength", "Scatter Strength"), &settings.ScatterStrength, 0.f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.opacity_of_scatter_particles_in_pupil_mode_paper", "Opacity of scatter particles in pupil mode (paper section 2.4).\n0 = transparent (no scatter), 1 = fully opaque."));

		ImGui::SliderInt(T("feature.post_processing.physical_glare.particle_count", "Particle Count"), &settings.ParticleCount, 0, 1000);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.number_of_scatter_particles_in_lens_vitreous_ritschel", "Number of scatter particles in lens/vitreous (Ritschel: 750).\nProduces ciliary corona needle pattern via Babinet's principle."));

		ImGui::SliderFloat(T("feature.post_processing.physical_glare.particle_size", "Particle Size"), &settings.ParticleSize, 0.5f, 5.f, "%.1f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.radius_of_each_particle_in_pixels", "Radius of each particle in pixels."));

		ImGui::SliderInt(T("feature.post_processing.physical_glare.grating_count", "Grating Count"), &settings.GratingCount, 0, 400);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.number_of_radial_lens_gratings_paper_section_2", "Number of radial lens gratings (paper section 2.4: Ritschel uses 200).\nProduces lenticular halo via edge diffraction."));

		if (settings.GratingCount > 0) {
			ImGui::SliderFloat(T("feature.post_processing.physical_glare.grating_strength", "Grating Strength"), &settings.GratingStrength, 0.f, 1.f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.opacity_of_lens_gratings_higher_stronger_lenticular_halo", "Opacity of lens gratings. Higher = stronger lenticular halo."));
		}

		ImGui::SliderFloat(T("feature.post_processing.physical_glare.tear_film_strength", "Tear Film Strength"), &settings.TearFilmStrength, 0.f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.simulates_tear_film_irregularities_on_the_cornea_surface", "Simulates tear film irregularities on the cornea surface.\nProduces flickering, sharp, irregular star spikes.\n0 = disabled (static PSF)."));

		if (settings.TearFilmStrength > 0.f) {
			ImGui::SliderFloat(T("feature.post_processing.physical_glare.tear_film_speed", "Tear Film Speed"), &settings.TearFilmSpeed, 0.1f, 8.f, "%.1f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.how_fast_the_tear_film_fluctuates_blink_refresh", "How fast the tear film fluctuates (blink refresh rate ~0.3Hz, breakup ~2-5Hz)."));

			ImGui::SliderInt(T("feature.post_processing.physical_glare.tear_film_complexity", "Tear Film Complexity"), &settings.TearFilmComplexity, 3, 16);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.number_of_angular_harmonics_more_more_spikes_finer", "Number of angular harmonics. More = more spikes, finer detail."));
		}

		ImGui::SeparatorText(T("feature.post_processing.physical_glare.section_lens_fibers", "Lens Fibers"));
		ImGui::SliderInt(T("feature.post_processing.physical_glare.suture_branches", "Suture Branches"), &settings.SutureBranches, 0, 8);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				T("feature.post_processing.physical_glare.lens_suture_lines_y_shaped_junctions_where_lens",
					"Lens suture lines: Y-shaped junctions where lens fiber cells meet.\n"
					"3 = young eye (anterior Y + posterior inverted Y = 6 spikes).\n"
					"More branches = older/more complex lens. 0 = disabled."));

		if (settings.SutureBranches > 0) {
			ImGui::SliderFloat(T("feature.post_processing.physical_glare.suture_strength", "Suture Strength"), &settings.SutureStrength, 0.f, 1.f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.opacity_of_suture_lines_higher_stronger_star_spikes", "Opacity of suture lines. Higher = stronger star spikes."));

			ImGui::SliderFloat(T("feature.post_processing.physical_glare.suture_width", "Suture Width"), &settings.SutureWidth, 0.5f, 5.f, "%.1f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.pixel_width_of_each_suture_line_thinner_sharper", "Pixel width of each suture line. Thinner = sharper spikes."));
		}

		ImGui::SliderInt(T("feature.post_processing.physical_glare.starburst_spikes", "Starburst Spikes"), &settings.StarburstCount, 0, 128);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				T("feature.post_processing.physical_glare.lens_fiber_radial_phase_grating_creates_many_thin",
					"Lens fiber radial phase grating.\nCreates many thin, sharp radial star spikes.\n"
					"Higher count = more spikes (typical human eye: 20-80). 0 = disabled."));

		if (settings.StarburstCount > 0) {
			ImGui::SliderFloat(T("feature.post_processing.physical_glare.starburst_strength", "Starburst Strength"), &settings.StarburstStrength, 0.f, 2.f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.phase_shift_strength_per_fiber_higher_brighter_spikes", "Phase shift strength per fiber. Higher = brighter spikes."));

			ImGui::SliderFloat(T("feature.post_processing.physical_glare.starburst_irregularity", "Starburst Irregularity"), &settings.StarburstIrregularity, 0.f, 1.f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text(
					T("feature.post_processing.physical_glare.random_variation_in_fiber_spacing_and_strength_0",
						"Random variation in fiber spacing and strength.\n"
						"0 = perfectly regular (even spikes).\n"
						"1 = maximally irregular (natural look)."));
		}

		if (ImGui::CollapsingHeader(T("feature.post_processing.physical_glare.eyelashes", "Eyelashes"))) {
			ImGui::Checkbox(T("feature.post_processing.physical_glare.enable_eyelashes", "Enable Eyelashes"), &settings.EnableEyelashes);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_glare.simulate_eyelash_occlusion_for_streak_effects_paper_section", "Simulate eyelash occlusion for streak effects (paper section 3.1)."));

			if (settings.EnableEyelashes) {
				ImGui::SliderInt(T("feature.post_processing.physical_glare.eyelash_count", "Eyelash Count"), &settings.EyelashCount, 5, 80);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T("feature.post_processing.physical_glare.total_number_of_eyelash_hairs_upper_lower", "Total number of eyelash hairs (upper + lower)."));

				ImGui::SliderFloat(T("feature.post_processing.physical_glare.eyelash_length", "Eyelash Length"), &settings.EyelashLength, 0.1f, 0.8f, "%.2f");
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T("feature.post_processing.physical_glare.length_of_eyelashes_relative_to_aperture_radius", "Length of eyelashes relative to aperture radius."));

				ImGui::SliderFloat(T("feature.post_processing.physical_glare.eyelash_curvature", "Eyelash Curvature"), &settings.EyelashCurvature, 0.f, 1.f, "%.2f");
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T("feature.post_processing.physical_glare.streak_curvature_via_uv_bending_paper_fig_3", "Streak curvature via UV bending (paper fig 3.7: sin(x) vertical offset)."));
			}
		}
	}

	ImGui::SeparatorText(T("feature.post_processing.physical_glare.section_diffraction", "Diffraction"));
	ImGui::SliderFloat(T("feature.post_processing.physical_glare.fresnel_exponent", "Fresnel Exponent"), &settings.FresnelExponent, 0.f, 80.f, "%.1f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_glare.fresnel_phase_at_aperture_edge_radians_paper_eq", "Fresnel phase at aperture edge (radians). Paper eq 2.12: e^(i*pi/(lambda*z) * r^2).\nHigher = more Fresnel rings. 0 = pure Fraunhofer (no rings)."));

	ImGui::SliderFloat(T("feature.post_processing.physical_glare.chromatic_spread", "Chromatic Spread"), &settings.ChromaticSpread, 0.f, 3.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_glare.multiplier_on_wavelength_dependent_uv_scaling_paper_section", "Multiplier on wavelength-dependent UV scaling (paper section 2.3: lambda/575nm).\n1.0 = physically correct. Higher = more rainbow spread. 0 = monochrome."));

	ImGui::SliderFloat(T("feature.post_processing.physical_glare.kernel_scale", "Kernel Scale"), &settings.KernelScale, 0.01f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			T("feature.post_processing.physical_glare.scale_of_the_glare_kernel_size_on_screen",
				"Scale of the glare kernel size on screen.\n"
				"1.0 = default. Smaller = more concentrated glare.\n"
				"Does not affect aperture physics."));

	ImGui::SeparatorText(T("feature.post_processing.physical_glare.section_quality", "Quality"));
	{
		const char* resNames[] = { "128", "256", "512", "1024" };
		int resValues[] = { 128, 256, 512, 1024 };
		int curIdx = 1;
		for (int i = 0; i < 4; i++)
			if (resValues[i] == settings.FFTResolution)
				curIdx = i;

		ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
		if (ImGui::Combo(T("feature.post_processing.physical_glare.fft_resolution", "FFT Resolution"), &curIdx, resNames, 4))
			settings.FFTResolution = resValues[curIdx];
		ImGui::EndDisabled();

		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_glare.resolution_of_the_fft_convolution_higher_sharper_starburst", "Resolution of the FFT convolution. Higher = sharper starburst but more expensive."));
	}

	ImGui::SliderFloat(T("feature.post_processing.physical_glare.padding_ratio", "Padding Ratio"), &settings.PaddingRatio, 0.f, 0.25f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			T("feature.post_processing.physical_glare.zero_padding_per_side_to_prevent_fft_wrap",
				"Zero-padding per side to prevent FFT wrap-around.\n"
				"0.25 = paper default (50%% effective resolution).\n"
				"0.1  = 80%% effective (recommended for high-res).\n"
				"0.0  = 100%% (maximum sharpness, may wrap at edges).\n"
				"Lower = sharper glare on high-res screens."));

	if (ImGui::CollapsingHeader(T("feature.post_processing.physical_glare.psf_shaping", "PSF Shaping"))) {
		ImGui::SliderFloat(T("feature.post_processing.physical_glare.psf_sharpness", "PSF Sharpness"), &settings.PSFSharpness, 0.2f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				T("feature.post_processing.physical_glare.dynamic_range_compression_exponent_paper_table_3_9",
					"Dynamic range compression exponent (paper Table 3.9: 0.45).\n"
					"Lower = wider/softer glare, higher = concentrated near light source.\n"
					"Increase if glare looks too blurry/spreads too far."));

		ImGui::SliderFloat(T("feature.post_processing.physical_glare.psf_noise_floor", "PSF Noise Floor"), &settings.PSFNoiseFloor, 0.f, 0.01f, "%.4f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				T("feature.post_processing.physical_glare.threshold_to_remove_low_level_fft_noise_from",
					"Threshold to remove low-level FFT noise from the PSF.\n"
					"Paper default: 0.001. Higher = cleaner glare wings."));
	}
}

void PhysicalGlare::RestoreDefaultSettings()
{
	settings = {};
}

void PhysicalGlare::LoadSettings(json& o_json)
{
	settings = o_json;
}

void PhysicalGlare::SaveSettings(json& o_json)
{
	o_json = settings;
}

PhysicalGlare::Settings PhysicalGlare::GetEffectiveSettings() const
{
	Settings effective = settings;
	// Lens mode only: a human pupil is not a camera aperture.
	if (const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr) {
		if (effective.ApertureMode == 0) {
			effective.FStop = cam->FNumber;
			effective.ApertureBlades = cam->ApertureBladeCount;
			effective.ApertureRotation = cam->ApertureBladeRotationDeg;
		}
	}
	return effective;
}

uint PhysicalGlare::NormaliseFFTResolution(int a_resolution)
{
	const uint clamped = std::clamp(static_cast<uint>(std::max(a_resolution, 0)), FFT_MIN, FFT_MAX);
	// Preserve at least the requested detail for hand-edited configurations.
	return std::bit_ceil(clamped);
}

PhysicalGlare::GlareCB PhysicalGlare::BuildConstants(const Settings& a_effective, float a_deltaTime, uint a_resolution, float a_width, float a_height) const
{
	return {
		.Threshold = exp2(a_effective.ThresholdEV - 3.0f),
		.Intensity = a_effective.Intensity,
		.ScatterStrength = a_effective.ScatterStrength,
		.ApertureMode = (uint)a_effective.ApertureMode,
		.ApertureBlades = a_effective.ApertureBlades,
		.ApertureRotation = a_effective.ApertureRotation * 3.14159265f / 180.f,
		.AdaptSpeed = a_effective.AdaptSpeed,
		.DeltaTime = a_deltaTime,
		.FFTResolution = a_resolution,
		.PaddingRatio = a_effective.PaddingRatio,
		.ScreenWidth = a_width,
		.ScreenHeight = a_height,
		.Padding = 0,
		.FresnelExponent = a_effective.FresnelExponent,
		.ChromaticSpread = a_effective.ChromaticSpread,
		.ApertureSize = 1.0f / std::max(a_effective.FStop, 1.0f),
		.PSFSharpness = a_effective.PSFSharpness,
		.PSFNoiseFloor = a_effective.PSFNoiseFloor,
		.EnableEyelashes = a_effective.EnableEyelashes ? 1u : 0u,
		.EyelashCurvature = a_effective.EyelashCurvature,
		// Eye mode
		.EyelashCount = (uint)a_effective.EyelashCount,
		.EyelashLength = a_effective.EyelashLength,
		.ParticleCount = (uint)a_effective.ParticleCount,
		.ParticleSize = a_effective.ParticleSize,
		.GratingCount = (uint)a_effective.GratingCount,
		.GratingStrength = a_effective.GratingStrength,
		.TearFilmStrength = a_effective.TearFilmStrength,
		.TearFilmSpeed = a_effective.TearFilmSpeed,
		.TearFilmComplexity = (uint)a_effective.TearFilmComplexity,
		.TearFilmTime = tearFilmTimeAccum,
		.SutureBranches = (uint)a_effective.SutureBranches,
		.SutureStrength = a_effective.SutureStrength,
		.SutureWidth = a_effective.SutureWidth,
		.StarburstCount = (uint)a_effective.StarburstCount,
		.StarburstStrength = a_effective.StarburstStrength,
		.StarburstIrregularity = a_effective.StarburstIrregularity,
		// Lens mode
		.DustCount = (uint)a_effective.DustCount,
		.DustSize = a_effective.DustSize,
		.BladeRoughnessFreq = (uint)a_effective.BladeRoughnessFreq,
		.BladeRoughnessAmp = a_effective.BladeRoughnessAmp,
		.ScratchCount = (uint)a_effective.ScratchCount,
		.ScratchOpacity = a_effective.ScratchOpacity,
		.ScratchLength = a_effective.ScratchLength,
		.ScratchWidth = a_effective.ScratchWidth,
		.SphericalAberration = a_effective.SphericalAberration,
		.UseAP1 = globals::features::linearLighting.IsACEScgActive() ? 1u : 0u,
		.KernelScale = a_effective.KernelScale,
	};
}
