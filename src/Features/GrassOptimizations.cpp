#include "GrassOptimizations.h"

#define I18N_KEY_PREFIX "feature.grass_optimizations."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	GrassOptimizations::Settings,
	FullDetailPixelSize,
	MinDensity,
	MeshCostBias,
	CostBiasStartDistance,
	InvisibleFadeCull,
	RenderDistanceOverride,
	EnableEdgeFade,
	EdgeFadeFraction,
	EnableOcclusionCulling,
	OcclusionDepthBias,
	OcclusionTightness,
	SimpleShadingPixelSize,
	CollisionDistance,
	EnableMeshLOD,
	EnableMidLOD,
	MidLODPixelSize,
	EnableFarLOD,
	FarLODPixelSize,
	MeshLODBandPixels)

void GrassOptimizations::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.CollisionDistance = std::clamp(settings.CollisionDistance, 0.0f, kMaxCollisionDistance);
	published.Publish(std::make_shared<const Settings>(settings));
}

void GrassOptimizations::SaveSettings(json& o_json)
{
	o_json = settings;
}

void GrassOptimizations::RestoreDefaultSettings()
{
	settings = {};
	published.Publish(std::make_shared<const Settings>(settings));
}

GrassOptimizations::Settings GrassOptimizations::VanillaSettings()
{
	Settings vanilla;
	vanilla.FullDetailPixelSize = 16.0f;
	vanilla.MinDensity = 1.0f;
	vanilla.MeshCostBias = 0.0f;
	vanilla.EnableEdgeFade = false;
	vanilla.EdgeFadeFraction = 0.0f;
	vanilla.SimpleShadingPixelSize = 0.0f;
	vanilla.EnableMeshLOD = false;
	vanilla.MidLODPixelSize = 8.0f;
	vanilla.FarLODPixelSize = 4.0f;
	return vanilla;
}

void GrassOptimizations::DrawSettings()
{
	ImGui::SeparatorText(T(TKEY("distance"), "Distance & Fade"));

	ImGui::SliderFloat(T(TKEY("render_distance_override"), "Grass Render Distance"), &settings.RenderDistanceOverride, 0.0f, 100000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("render_distance_override_tooltip"),
							  "Max grass render distance in units. 0 = use the game's INI cap (fGrassStartFadeDistance + fGrassFadeRange). Any grass beyond the vanilla range or this range will be removed."));
	}

	ImGui::Checkbox(T(TKEY("edge_fade"), "Soften Grass Edge"), &settings.EnableEdgeFade);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("edge_fade_tooltip"),
							  "Applies a vanilla-style grass fade near the Grass Optimizations render limit. Adjust its width in Advanced."));
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("density"), "Density"));

	Util::PercentageSlider(T(TKEY("min_density"), "Minimum Density"), &settings.MinDensity);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("min_density_tooltip"),
							  "The lowest density targeted by thinning."));
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("performance"), "Performance"));

	Util::PercentageSlider(T(TKEY("mesh_cost_bias"), "Mesh Cost Bias"), &settings.MeshCostBias);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("mesh_cost_bias_tooltip"),
							  "Higher values thin grass meshes with more triangles earlier and shorten their draw distance. At 0%, mesh cost has no effect."));
	}

	ImGui::Checkbox(T(TKEY("occlusion_culling"), "Occlusion Culling"), &settings.EnableOcclusionCulling);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("occlusion_culling_tooltip"),
							  "Skips grass hidden behind rocks, buildings and NPCs. Depending on how much grass is not visible, this may cost more than its benefits. If you see grass flickering when moving, try disabling this. Terrain such as hills is not treated as an occluder when Terrain Blending is enabled, which reduces the benefit."));
	}

	ImGui::Checkbox(T(TKEY("enable_mesh_lod"), "Enable Mesh LOD"), &settings.EnableMeshLOD);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_mesh_lod_tooltip"),
							  "Improves performance by swapping distant grass instances for a simpler LOD mesh, in two bands. Requires an LOD .nif per grass type at meshes\\LOD\\Grass\\<source-mesh-name>_LOD0.nif, plus an optional _LOD1.nif for the far band. Grass with no LOD mesh keeps its full mesh."));
	}

	ImGui::Spacing();
	if (ImGui::CollapsingHeader(T("menu.features.advanced", "Advanced"))) {
		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("mesh_cost"), "Mesh Cost"));

		ImGui::SliderFloat(T(TKEY("cost_bias_start_distance"), "Cost Bias Start Distance"), &settings.CostBiasStartDistance, 0.0f, 20000.0f, "%.0f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				T(TKEY("cost_bias_start_distance_tooltip"),
					"The bias starts at this distance and reaches full strength at twice this distance. Set to 0 to apply it everywhere."),
				Util::Units::FormatDistance(settings.CostBiasStartDistance)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("culling"), "Culling"));

		ImGui::BeginDisabled(!settings.EnableEdgeFade);
		Util::PercentageSlider(T(TKEY("edge_fade_width"), "Edge Fade Width"), &settings.EdgeFadeFraction, 0.0f, 100.0f, "%.1f %%", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("edge_fade_width_tooltip"),
								  "Percentage of the effective grass render distance covered by the edge fade. At 25%, the fade starts three quarters of the way to the render limit. At 0%, the edge fade is disabled."));
		}
		ImGui::EndDisabled();

		ImGui::SliderFloat(T(TKEY("invisible_fade_cull"), "Invisible Fade Cull"), &settings.InvisibleFadeCull, 0.0f, 0.5f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("invisible_fade_cull_tooltip"),
								  "Skip drawing grass whose transparency is below this threshold. Grass with a fade value of zero is completely invisible and thus is removed early for performance reasons."));
		}

		Util::PercentageSlider(T(TKEY("occlusion_bias"), "Occlusion Bias"), &settings.OcclusionDepthBias, 0.0f, 20.0f);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("occlusion_bias_tooltip"),
								  "How far behind an occluder grass must sit before Occlusion Culling removes it, as a percentage of the occluder's distance from the camera, so it behaves the same near and far. Raise this if grass disappears around the edges of rocks and hills, lower it to reclaim more performance. Has no effect unless Occlusion Culling is enabled."));
		}

		ImGui::SliderFloat(T(TKEY("occlusion_tightness"), "Occlusion Tightness"), &settings.OcclusionTightness, 0.25f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("occlusion_tightness_tooltip"),
								  "How small each grass instance is treated as when testing whether it is hidden. At 1.0 grass is culled only once its nearest point is hidden. Lower values shrink both its footprint and that test depth, culling more grass behind occluders for extra performance at the cost of more popping along the edges of rocks and hills. Only affects per-instance culling, never whole patches, and has no effect unless Occlusion Culling is enabled."));
		}

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("mesh_lod"), "Detail & LOD"));

		ImGui::SliderFloat(T(TKEY("full_detail_pixel_size"), "Thin Grass Below"), &settings.FullDetailPixelSize, 4.0f, 128.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("full_detail_pixel_size_tooltip"),
								  "Grass that is visually smaller than this on screen is gradually thinned out, down to Minimum Density. Raise it to thin grass closer to you and improve performance. Lower it to keep distant grass thicker."));
		}

		ImGui::SliderFloat(T(TKEY("simple_shading_px"), "Simple Shading Below"), &settings.SimpleShadingPixelSize, 0.0f, 32.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("simple_shading_px_tooltip"),
								  "Grass instances smaller than this size on screen will skip barely visible detail including contact shadows, specular highlights, and other complex grass visual elements. Zero disables this feature."));
		}

		ImGui::BeginDisabled(!settings.EnableMeshLOD);

		ImGui::Checkbox(T(TKEY("enable_mid_lod"), "Enable Middle LOD"), &settings.EnableMidLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_mid_lod_tooltip"),
								  "Swaps mid-distance grass to the _LOD0.nif mesh. With this off, grass stays on its full mesh until the far band takes over."));
		}

		ImGui::SliderFloat(T(TKEY("mid_lod_pixel_size"), "Middle LOD Pixel Size"), &settings.MidLODPixelSize, 1.0f, 64.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mid_lod_pixel_size_tooltip"),
								  "Instances whose on-screen radius is below this but above the Far LOD Pixel Size swap to the _LOD0.nif mesh."));
		}

		ImGui::Checkbox(T(TKEY("enable_far_lod"), "Enable Far LOD"), &settings.EnableFarLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_far_lod_tooltip"),
								  "Swaps the most distant grass to the _LOD1.nif mesh. Grass types without that file reuse their _LOD0.nif, so the far band still gets its own brightness."));
		}

		ImGui::SliderFloat(T(TKEY("far_lod_pixel_size"), "Far LOD Pixel Size"), &settings.FarLODPixelSize, 1.0f, 64.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("far_lod_pixel_size_tooltip"),
								  "Instances whose on-screen radius is below this swap to the _LOD1.nif mesh. Values above the Middle LOD Pixel Size are clamped to it, since the far band is always the more distant of the two."));
		}

		ImGui::SliderFloat(T(TKEY("mesh_lod_band"), "Mesh LOD Transition Band"), &settings.MeshLODBandPixels, 0.0f, 16.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mesh_lod_band_tooltip"),
								  "The range of on-screen sizes over which a random amount of meshes are swapped out before completely transitioning to the next LOD. Applies to both transitions. A wider range results in a smoother transition. Grass without a middle LOD mesh always uses a wide range for its far transition."));
		}

		ImGui::EndDisabled();

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("collision"), "Collision"));

		ImGui::SliderFloat(T(TKEY("collision_distance"), "Collision Distance"), &settings.CollisionDistance, 0.0f, kMaxCollisionDistance, "%.0f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				T(TKEY("collision_distance_tooltip"),
					"Grass beyond this distance skips any collision detection. Zero disables collision on all grass. Requires the Grass Collision feature."),
				Util::Units::FormatDistance(settings.CollisionDistance)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}
	}

	published.Publish(std::make_shared<const Settings>(settings));
}

#undef I18N_KEY_PREFIX
