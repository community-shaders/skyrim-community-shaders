#include "Border.h"

#include "I18n/I18n.h"
#include "Util.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Border::Settings,
	BorderColor,
	DepthThreshold,
	Scale)

void Border::DrawSettings()
{
	ImGui::ColorEdit3(T("feature.post_processing.border.border_color", "Border Color"), reinterpret_cast<float*>(&settings.BorderColor));
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.border.the_color_of_the_border", "The color of the border."));

	ImGui::SliderFloat(T("feature.post_processing.border.depth_threshold", "Depth Threshold"), &settings.DepthThreshold, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.border.the_depth_threshold_for_the_border_effect", "The depth threshold for the border effect."));

	ImGui::SliderFloat4(T("feature.post_processing.border.scale_top_down_left_right", "Scale (Top, Down, Left, Right)"), reinterpret_cast<float*>(&settings.Scale), 0.f, 0.5f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.border.the_scale_of_the_border_on_each_side", "The scale of the border on each side of the screen."));
}

void Border::RestoreDefaultSettings()
{
	settings = {};
}

void Border::LoadSettings(json& o_json)
{
	settings = o_json;
}

void Border::SaveSettings(json& o_json)
{
	o_json = settings;
}

Border::BorderCB Border::Constants(float2 a_dim) const
{
	return {
		.BorderColor = float4(settings.BorderColor.x, settings.BorderColor.y, settings.BorderColor.z, settings.DepthThreshold),
		.Scale = settings.Scale,
		.BufferDim = float4(a_dim.x, a_dim.y, 1.f / a_dim.x, 1.f / a_dim.y)
	};
}
