#pragma once

#include "PostProcessFeature.h"

struct Border : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Border"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.border.name", "Border"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.border.description", "Add colored border, optionally with depth threshold."); }
	virtual inline bool DrawAfterColorGrading() const override { return true; }
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	struct Settings
	{
		float3 BorderColor = { 0.f, 0.f, 0.f };
		float DepthThreshold = 0.f;
		float4 Scale = { 0.f, 0.f, 0.f, 0.f };
	} settings;

	struct alignas(16) BorderCB
	{
		float4 BorderColor;
		float4 Scale;
		float4 BufferDim;
	};

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;

	/** @brief The constants for a dispatch over a_dim pixels. The ORG chain latches them (Passes/Border.cpp). */
	BorderCB Constants(float2 a_dim) const;
};
