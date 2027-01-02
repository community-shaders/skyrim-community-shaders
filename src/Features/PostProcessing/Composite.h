#pragma once

#include "PostProcessFeature.h"

struct Composite : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Composite"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.composite.name", "Composite"); }
	virtual inline std::string GetDesc() const override
	{
		return T("feature.post_processing.composite.description",
			"Composites Bloom, Lens Flare, Physical Glare, and Auto Exposure onto the main image. "
			"Applies exposure (SceneColor * Exposure + Bloom * Exposure) before Color Grading. "
			"Automatically enabled when any contributing feature is active.");
	}
	virtual bool IsVisible() const override { return false; }
	virtual bool IsAutoEnabled() const override { return true; }
	virtual void UpdateAutoEnabled() override;
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	struct alignas(16) CompositeCB
	{
		float OutputSize[2];
		float FlareSize[2];
		float FlareTint[3];
		float FlareIntensity;
		float BloomRadius;
		float BloomIntensity;
		float HasPhysicalFlare;
		float HasPhysicalLens;
	};
	static_assert(sizeof(CompositeCB) == 48 && offsetof(CompositeCB, HasPhysicalLens) == 44, "Composite/composite.ps.hlsl's CompositeConstants has this layout");

	virtual void RestoreDefaultSettings() override {}
	virtual void LoadSettings(json&) override {}
	virtual void SaveSettings(json&) override {}
	virtual void DrawSettings() override {}

	/**
	 * @brief This frame's composite constants for an output of a_outputSize pixels: the bloom sampling when a_bloom, the lens
	 * flare's tint and intensity when a_flare (zero otherwise), and the physical lens flare and camera map flags. FlareSize is left
	 * zero: the ORG chain sets it from the image Lens Flare published (Passes/Composite.cpp).
	 */
	CompositeCB Constants(float2 a_outputSize, bool a_bloom, bool a_flare, bool a_physicalFlare = false, bool a_physicalLens = false) const;
};
