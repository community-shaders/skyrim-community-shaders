#include "TerrainBlending.h"
#include "Snapshot/EngineReads.h"

#include "Features/TerrainBlending/TerrainBlendingPasses.h"

#include "Diagnostics/Capture/Helpers.h"
#include "ExtendedMaterials.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "ShaderCache.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.terrain_blending."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TerrainBlending::Settings,
	Enabled)

TerrainBlending::TerrainBlending()
{
	CS_BIND_SETTINGS("TerrainBlending", settings, Enabled);
}

TerrainBlending::GpuSettings TerrainBlending::GetCommonBufferData() const
{
	return { .Enabled = FrameEnabled() };
}

bool TerrainBlending::FrameEnabled() const
{
	return settings.Enabled.Adopted() != 0;
}

void TerrainBlending::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable"), "Enable Terrain Blending"), settings.Enabled);

	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_tooltip"), "Enable seamless blending between terrain and objects."));
	}
}

void TerrainBlending::LoadSettings(json& o_json)
{
	settings = o_json;
}

void TerrainBlending::SaveSettings(json& o_json)
{
	o_json = settings;
}

bool TerrainBlending::BlendsDepth() const
{
	return loaded && FrameEnabled() && !globals::features::extendedMaterials.TerrainVTActive();
}

void TerrainBlending::SetupResources()
{
	D3D11_TEXTURE2D_DESC texDesc;
	REX::W32::AsReal(CS_ENGINE_READ(Renderer, globals::game::renderer)->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture)->GetDesc(&texDesc);
	TerrainBlendingPasses::Get().Setup(texDesc);
}

void TerrainBlending::PostPostLoad()
{
	Diagnostics::Capture::RegisterSnapshot("terrain-blending.json", Diagnostics::Capture::Thread::Render, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return globals::features::terrainBlending.DescribeState(); });
}

std::string TerrainBlending::DescribeState() const
{
	const auto& graph = TerrainBlendingPasses::Get();
	json j;
	j["enabledThisFrame"] = FrameEnabled();
	j["blendsDepth"] = BlendsDepth();
	// The terrain virtual texture replaces the depth blend.
	j["terrainVT"] = globals::features::extendedMaterials.TerrainVTActive();
	j["graphHoldsBlend"] = graph.Holds();
	j["eye"] = { eyePosition.x, eyePosition.y, eyePosition.z };
	return j.dump(1);
}

void TerrainBlending::DataLoaded()
{
	auto bEnableLandFade = CS_ENGINE_READ(Ini, RE::GetINISetting("bEnableLandFade:Display"));
	bEnableLandFade->data.b = false;
}

void TerrainBlending::AroundDepthPass(void (*a_render)(bool, bool), bool a1, bool a2)
{
	auto& graph = TerrainBlendingPasses::Get();
	eyePosition = Util::GetEyePosition();
	graph.BeginFrame(BlendsDepth());
	{
		ZoneScopedN("Terrain Depth - Game Render");
		a_render(a1, a2);
	}
	graph.Blend();
}

#undef I18N_KEY_PREFIX
