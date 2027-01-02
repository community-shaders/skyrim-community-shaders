#include "ViewAtmosphere.h"
#include "Snapshot/FrameCamera.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "Features/PhysicalSky.h"
#include "Features/ViewAtmosphere/ViewAtmospherePasses.h"
#include "Features/ViewAtmosphere/ViewAtmosphereReflection.h"
#include "RenderGraph/Frame/Declare.h"
#include "State.h"
#include "Util.h"
#include "Utils/GpuBlock.h"

#define I18N_KEY_PREFIX "feature.view_atmosphere."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ViewAtmosphere::Settings,
	enabled,
	nearPixelSize,
	nearSlices,
	middlePixelSize,
	middleSlices,
	distantPixelSize,
	distantSlices,
	historyMissSamples,
	nearRange,
	localRange,
	historyWeight,
	sampleJitter,
	shadowBias,
	depthDistribution,
	lookupJitter)

ViewAtmosphere::ViewAtmosphere()
{
	CS_BIND_SETTINGS("ViewAtmosphere", settings, enabled, nearPixelSize, nearSlices, middlePixelSize, middleSlices, distantPixelSize, distantSlices);
}

namespace
{
	using AtmosphereCpu = ViewAtmosphere::Settings;
	using AtmosphereGpu = ViewAtmosphere::GpuSettings;

	using AtmosphereGpuBlock = CS::GpuBlock<AtmosphereGpu,
		CS::GpuField<&AtmosphereCpu::enabled, &AtmosphereGpu::enabled>,
		CS::GpuField<&AtmosphereCpu::nearPixelSize, &AtmosphereGpu::nearPixelSize>,
		CS::GpuField<&AtmosphereCpu::nearSlices, &AtmosphereGpu::nearSlices>,
		CS::GpuField<&AtmosphereCpu::middlePixelSize, &AtmosphereGpu::middlePixelSize>,
		CS::GpuField<&AtmosphereCpu::middleSlices, &AtmosphereGpu::middleSlices>,
		CS::GpuField<&AtmosphereCpu::distantPixelSize, &AtmosphereGpu::distantPixelSize>,
		CS::GpuField<&AtmosphereCpu::distantSlices, &AtmosphereGpu::distantSlices>,
		CS::GpuField<&AtmosphereCpu::historyMissSamples, &AtmosphereGpu::historyMissSamples>,
		CS::GpuField<&AtmosphereCpu::nearRange, &AtmosphereGpu::nearRange>,
		CS::GpuField<&AtmosphereCpu::localRange, &AtmosphereGpu::localRange>,
		CS::GpuField<&AtmosphereCpu::historyWeight, &AtmosphereGpu::historyWeight>,
		CS::GpuField<&AtmosphereCpu::sampleJitter, &AtmosphereGpu::sampleJitter>,
		CS::GpuField<&AtmosphereCpu::shadowBias, &AtmosphereGpu::shadowBias>,
		CS::GpuField<&AtmosphereCpu::depthDistribution, &AtmosphereGpu::depthDistribution>,
		CS::GpuField<&AtmosphereCpu::lookupJitter, &AtmosphereGpu::lookupJitter>>;
	static_assert(AtmosphereGpuBlock::kMappedBytes == sizeof(AtmosphereGpu) - sizeof(AtmosphereGpu::padding), "an atmosphere constant has no entry in the map");
}

ViewAtmosphere::GpuSettings ViewAtmosphere::GetCommonBufferData() const
{
	return AtmosphereGpuBlock::Fill(settings);
}

void ViewAtmosphere::LoadSettings(json& value)
{
	settings = value;
	const Settings defaults;
	const auto bounded = [](float input, float fallback, float minimum, float maximum) {
		return std::clamp(std::isfinite(input) ? input : fallback, minimum, maximum);
	};
	settings.enabled = settings.enabled.Get() != 0 ? 1u : 0u;
	settings.nearPixelSize = std::clamp(settings.nearPixelSize.Get(), 4u, 64u);
	settings.middlePixelSize = std::clamp(settings.middlePixelSize.Get(), settings.nearPixelSize.Get(), 64u);
	settings.distantPixelSize = std::clamp(settings.distantPixelSize.Get(), settings.nearPixelSize.Get(), 64u);
	settings.nearSlices = std::clamp(settings.nearSlices.Get(), 16u, 160u);
	settings.middleSlices = std::clamp(settings.middleSlices.Get(), 16u, 160u);
	settings.distantSlices = std::clamp(settings.distantSlices.Get(), 16u, 160u);
	settings.historyMissSamples = std::clamp(settings.historyMissSamples, 1u, 16u);
	settings.nearRange = bounded(settings.nearRange, defaults.nearRange, 15.0f / Util::Units::GAME_UNIT_TO_M, 700.0f / Util::Units::GAME_UNIT_TO_M);
	settings.localRange = bounded(settings.localRange, defaults.localRange, std::max(30.0f / Util::Units::GAME_UNIT_TO_M, settings.nearRange + 1000.0f), 3000.0f / Util::Units::GAME_UNIT_TO_M);
	settings.historyWeight = bounded(settings.historyWeight, defaults.historyWeight, 0.0f, 0.99f);
	settings.sampleJitter = bounded(settings.sampleJitter, defaults.sampleJitter, 0.0f, 1.0f);
	settings.shadowBias = bounded(settings.shadowBias, defaults.shadowBias, 0.0f, 0.05f);
	settings.depthDistribution = bounded(settings.depthDistribution, defaults.depthDistribution, 1.0f, 128.0f);
	settings.lookupJitter = bounded(settings.lookupJitter, defaults.lookupJitter, 0.0f, 1.0f);
}

void ViewAtmosphere::SaveSettings(json& value)
{
	value = settings;
}

void ViewAtmosphere::RestoreDefaultSettings()
{
	settings = {};
}

std::pair<std::string, std::vector<std::string>> ViewAtmosphere::GetFeatureSummary()
{
	return { T(TKEY("description"), "Shared rendering quality and composition for Physical Sky and Exponential Height Fog."),
		{ T(TKEY("quality_summary"), "One global set of grid and sampling controls"),
			T(TKEY("composition_summary"), "Atmosphere, fog and clouds composed after water") } };
}

void ViewAtmosphere::DrawSettings()
{
	ImGui::TextWrapped("%s", T(TKEY("ownership_hint"), "These settings control rendering quality, not the weather. Configure atmosphere and cloud appearance in Physical Sky, and fog density and lighting in Exponential Height Fog."));
	Util::Checkbox(T(TKEY("shared_volume"), "Use Shared Atmosphere and Fog Volume"), settings.enabled);
	const bool enabled = settings.enabled.Get() != 0;
	ImGui::TextWrapped("%s", T(TKEY("shared_hint"), "The shared volume requires active Physical Sky. Otherwise aerial perspective uses its LUT and volumetric fog uses separate volumes. Quality settings below also apply to standalone volumetric fog. Reflections use a separate low-resolution atmosphere and fog cache when the shared volume is enabled."));
	ImGui::TextUnformatted(IsPrepared() ? T(TKEY("status_shared"), "Active: shared atmosphere and fog volume") : T(TKEY("status_separate"), "Active: separate rendering paths"));

	const int minPixels = 4, maxPixels = 64, minSlices = 16, maxSlices = 160;
	const auto distanceSlider = [](const char* label, float& value, float minimum, float maximum) {
		float meters = value * Util::Units::GAME_UNIT_TO_M;
		if (ImGui::SliderFloat(label, &meters, minimum, maximum, "%.1f m", ImGuiSliderFlags_AlwaysClamp))
			value = meters / Util::Units::GAME_UNIT_TO_M;
	};
	ImGui::SeparatorText(T(TKEY("grid_quality"), "Grid Quality"));
	ImGui::TextWrapped("%s", T(TKEY("grid_hint"), "Smaller pixel sizes and more depth slices improve detail at a higher cost. The shared volume continues beyond the local range to 40 km; standalone volumetric fog ends at the local range."));
	distanceSlider(T(TKEY("near_range"), "Near Grid End"), settings.nearRange, 15.0f, std::min(700.0f, (settings.localRange - 1000.0f) * Util::Units::GAME_UNIT_TO_M));
	distanceSlider(T(TKEY("local_range"), "Local Volume End"), settings.localRange, std::max(30.0f, (settings.nearRange + 1000.0f) * Util::Units::GAME_UNIT_TO_M), 3000.0f);
	if (Util::SliderInt(T(TKEY("near_pixels"), "Near Grid Pixel Size"), settings.nearPixelSize, minPixels, maxPixels, "%d", ImGuiSliderFlags_AlwaysClamp)) {
		settings.middlePixelSize = std::max(settings.middlePixelSize.Get(), settings.nearPixelSize.Get());
		settings.distantPixelSize = std::max(settings.distantPixelSize.Get(), settings.nearPixelSize.Get());
	}
	const uint32_t nearPixels = settings.nearPixelSize;
	Util::SliderInt(T(TKEY("near_slices"), "Near Grid Depth Slices"), settings.nearSlices, minSlices, maxSlices, "%d", ImGuiSliderFlags_AlwaysClamp);
	Util::SliderInt(T(TKEY("middle_pixels"), "Middle Grid Pixel Size"), settings.middlePixelSize, static_cast<int>(nearPixels), maxPixels, "%d", ImGuiSliderFlags_AlwaysClamp);
	Util::SliderInt(T(TKEY("middle_slices"), "Middle Grid Depth Slices"), settings.middleSlices, minSlices, maxSlices, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (enabled && globals::features::physicalSky.loaded && globals::features::physicalSky.cbData.enabled) {
		Util::SliderInt(T(TKEY("distant_pixels"), "Distant Atmosphere Pixel Size"), settings.distantPixelSize, static_cast<int>(nearPixels), maxPixels, "%d", ImGuiSliderFlags_AlwaysClamp);
		Util::SliderInt(T(TKEY("distant_slices"), "Distant Atmosphere Depth Slices"), settings.distantSlices, minSlices, maxSlices, "%d", ImGuiSliderFlags_AlwaysClamp);
	}
	ImGui::SeparatorText(T(TKEY("sampling"), "Sampling"));
	ImGui::SliderFloat(T(TKEY("history_weight"), "Temporal History Weight"), &settings.historyWeight, 0.0f, 0.99f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("sample_jitter"), "Sample Jitter"), &settings.sampleJitter, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("shadow_bias"), "Directional Shadow Bias"), &settings.shadowBias, 0.0f, 0.05f, "%.4f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::TextWrapped("%s", T(TKEY("sampling_hint"), "More history reduces noise but reacts more slowly. Sample jitter moves lighting samples inside each cell. Excessive shadow bias can cause light leaks."));
	if (!IsPrepared() && ImGui::TreeNode(T(TKEY("standalone_sampling"), "Standalone Fog Sampling"))) {
		ImGui::TextWrapped("%s", T(TKEY("standalone_hint"), "These controls only affect the separate volumetric fog path."));
		ImGui::SliderFloat(T(TKEY("depth_distribution"), "Depth Distribution Scale"), &settings.depthDistribution, 1.0f, 128.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
		const uint32_t minMiss = 1, maxMiss = 16;
		ImGui::SliderScalar(T(TKEY("history_miss_samples"), "History Miss Samples"), ImGuiDataType_U32, &settings.historyMissSamples, &minMiss, &maxMiss, "%u", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("lookup_jitter"), "Lookup Jitter"), &settings.lookupJitter, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::TreePop();
	}
}

#undef I18N_KEY_PREFIX

void ViewAtmosphere::SetupResources()
{
	ViewAtmospherePasses::Get().Setup();
	ViewAtmosphereReflection::Get().Setup();
}

ViewAtmosphere::AtlasLayout ViewAtmosphere::LayoutAt(const RenderGraph::Frame::Inputs& a_in) const
{
	// A cell covers a number of rendered pixels, so the grids get smaller with the render resolution when upscaling. They still cover
	// the whole view.
	const auto render = a_in.Get(RenderGraph::Frame::Vars::RenderSize());
	const float2 screen{ static_cast<float>(render.width), static_cast<float>(render.height) };
	const auto pixels = [&](const auto& a_setting) { return std::clamp(a_in.Get(a_setting), 4u, 64u); };
	const auto slices = [&](const auto& a_setting) { return std::clamp(a_in.Get(a_setting), 16u, 160u); };
	// The later grids are never finer than the near grid.
	const uint32_t pixelSize = pixels(settings.nearPixelSize);
	const uint32_t sizes[3] = { pixelSize, std::max(pixelSize, pixels(settings.middlePixelSize)), std::max(pixelSize, pixels(settings.distantPixelSize)) };
	const uint32_t layers[3] = { slices(settings.nearSlices), slices(settings.middleSlices), slices(settings.distantSlices) };
	AtlasLayout layout{};
	uint32_t gridScale[3] = { 1u, 1u, 1u };
	// While the atlas is over 8 M texels, the largest grid gets coarser.
	for (;;) {
		for (uint32_t i = 0; i < 3; ++i)
			layout.size[i] = { std::max(1u, uint32_t(std::ceil(screen.x / (sizes[i] * gridScale[i])))),
				std::max(1u, uint32_t(std::ceil(screen.y / (sizes[i] * gridScale[i])))), layers[i], 0u };
		layout.offset[0] = { 0, 0, 0, 0 };
		layout.offset[1] = { layout.size[2].x, layout.size[0].y, 0, 0 };
		layout.offset[2] = { 0, layout.size[0].y, 0, 0 };
		layout.atlas = { std::max(layout.size[0].x, layout.size[1].x + layout.size[2].x), layout.size[0].y + std::max(layout.size[1].y, layout.size[2].y),
			std::max({ layers[0], layers[1], layers[2] }) + 1u, 0 };
		if (uint64_t(layout.atlas.x) * layout.atlas.y * layout.atlas.z <= 8ull * 1024ull * 1024ull)
			return layout;
		uint32_t largestGrid = 0;
		uint64_t largestSize = 0;
		for (uint32_t i = 0; i < 3; ++i) {
			const auto size = layout.size[i];
			const uint64_t volume = uint64_t(size.x) * size.y * (size.z + 1u);
			if (volume > largestSize) {
				largestGrid = i;
				largestSize = volume;
			}
		}
		++gridScale[largestGrid];
	}
}

ViewAtmosphere::Parameters ViewAtmosphere::ParametersFor(const AtlasLayout& a_layout, bool a_useFog) const
{
	const float maxDistance = 40000.0f / Util::Units::GAME_UNIT_TO_M;
	const float nearEnd = std::clamp(settings.nearRange, 1000.0f, maxDistance * 0.1f);
	const float middleEnd = std::clamp(settings.localRange, nearEnd + 1000.0f, maxDistance * 0.5f);
	const float ends[4] = { 0.0f, nearEnd, middleEnd, maxDistance };
	Parameters next{};
	for (uint32_t i = 0; i < 3; ++i) {
		auto& grid = next.grids[i];
		grid.size = a_layout.size[i];
		grid.offset = a_layout.offset[i];
		const float scale = i == 0 ? 10.0f / Util::Units::GAME_UNIT_TO_M : ends[i];
		grid.depth = float4{ ends[i], ends[i + 1], scale, std::log2(1.0f + (ends[i + 1] - ends[i]) / scale) };
	}
	next.atlas = a_layout.atlas;
	next.flags = { 1u, uint32_t(a_useFog), 0u, 0u };
	const bool temporal = Util::GetTemporal();
	const float historyWeight = std::clamp(settings.historyWeight, 0.0f, 0.99f);
	next.history = float4{ temporal ? historyWeight : 0.0f,
		temporal && historyWeight > 0.0f ? 1.0f : 0.0f,
		temporal && historyWeight > 0.0f ? std::clamp(settings.sampleJitter, 0.0f, 1.0f) : 0.0f, 0 };
	next.clipToWorld = Snapshot::FrameCamera::Main().GetCameraViewProjUnjittered().Invert();
	return next;
}

void ViewAtmosphere::Prepare()
{
	ViewAtmospherePasses::Get().Prepass();
}

bool ViewAtmosphere::IsPrepared() const
{
	return ViewAtmospherePasses::Get().SharedVolumeActive();
}

std::array<std::uint32_t, 64> ViewAtmosphere::ReflectionParameters(bool a_useFog, std::uint32_t a_inputs)
{
	Parameters reflection{};
	reflection.grids[0].size = { 32, 32, 32, 0 };
	const float offset = 10.0f / Util::Units::GAME_UNIT_TO_M;
	const float distance = 40000.0f / Util::Units::GAME_UNIT_TO_M;
	reflection.grids[0].depth = float4{ 0, distance, offset, std::log2(1.0f + distance / offset) };
	reflection.atlas = { 32, 32, 32, 0 };
	reflection.flags = { 1u, uint32_t(a_useFog), a_inputs, 1u };
	std::array<std::uint32_t, 64> words{};
	static_assert(sizeof(words) == sizeof(reflection));
	std::memcpy(words.data(), &reflection, sizeof(reflection));
	return words;
}

bool ViewAtmosphere::CompositeEnabled() const
{
	return ViewAtmospherePasses::Get().CompositeActive();
}

std::uint32_t ViewAtmosphere::CompositeState() const
{
	const auto& graph = ViewAtmospherePasses::Get();
	if (!graph.CompositeActive())
		return 0u;
	return graph.SharedVolumeActive() ? 3u : 1u;
}

void ViewAtmosphere::CompositeAfterWater()
{
	ViewAtmospherePasses::Get().CompositeAfterWater();
}
