#pragma once
// Disable warning about structure padding due to alignment specifier
#pragma warning(disable: 4324)

/**
 * Motion Blur Effect
 *
 * Three-pass compute shader approach based on CoD:AW:
 * 1. Reduction: Horizontal pass to [grid×height], then vertical to [grid×grid]
 * 2. Neighbor: Calculate neighborhood max velocities in 3×3 grid groups
 * 3. Blur: Apply motion blur using neighborhood velocities and depth comparison
 */

#include "PostProcessFeature.h"

struct MotionBlur : public PostProcessFeature
{
	// Feature interface
	inline std::string GetType() const override { return "Motion Blur"; }
	inline std::string GetDisplayName() const override { return T("feature.post_processing.motion_blur.name", "Motion Blur"); }
	inline std::string GetDesc() const override
	{
		return T("feature.post_processing.motion_blur.description", "Creates cinematic motion blur based on camera and object movement.");
	}
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	// Constants
	static constexpr int FixedGridSize = 20;

	// Motion scale presets
	enum class MotionScale
	{
		VeryShort = 0,
		Short = 1,
		Medium = 2,
		Long = 3,
		VeryLong = 4
	};

	// Settings
	struct Settings
	{
		float VelocityScale = 300.0f;  // Will be mapped from MotionScale
		int SampleCount = 8;           // Doubled internally before sending to shader
		MotionScale ScalePreset = MotionScale::VeryLong;
	};
	Settings settings;

	// Function to map MotionScale enum to actual velocity scale value
	float GetScaleValueFromPreset(MotionScale preset) const
	{
		switch (preset) {
		case MotionScale::VeryShort:
			return 100.0f;
		case MotionScale::Short:
			return 200.0f;
		case MotionScale::Medium:
			return 300.0f;
		case MotionScale::Long:
			return 400.0f;
		case MotionScale::VeryLong:
			return 500.0f;
		default:
			return 300.0f;
		}
	}

	// Constant buffer structs
	struct alignas(16) MotionBlurConstantBuffer
	{
		float4 VelocityParams;  // x: velocity scale, yz: motion-vector source/display scale
		int32_t SampleCount;
		float Padding[3] = {};
	};

	struct alignas(16) ReductionPassConstantBuffer
	{
		float4 VelocityParams;    // x: velocity scale, yz: motion-vector source/display scale
		float4 TargetResolution;  // xy: output color resolution
	};

	// Interface methods
	void RestoreDefaultSettings() override;
	void LoadSettings(json&) override;
	void SaveSettings(json&) override;
	void DrawSettings() override;

	/** @brief One frame's constants for the blur pass and the reduction passes. */
	struct FrameConstants
	{
		MotionBlurConstantBuffer blur;
		ReductionPassConstantBuffer reduction;
	};

	/**
	 * @brief This frame's constants for an output of a_targetResolution pixels (the full texture size): the velocity scale from
	 * the preset, or from Cinematic Camera's shutter angle while it drives the lens, and the motion vectors' scale under
	 * upscaling. The ORG chain latches them (Passes/MotionBlur.cpp).
	 */
	FrameConstants Constants(float2 a_targetResolution) const;
};
