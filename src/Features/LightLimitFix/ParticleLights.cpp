// Particle lights: effect particles whose texture has a config in Data\ParticleLights become point lights.
// This file loads those configs, reads each particle's color from its vertices and material, and queues it.
// Each frame the queued particles are added to the light buffer next to the scene's lights.
// Where CS draws the frame no engine pass draws them: Drawcall Limit Fix follows the sprites (Integrations/LightLimitFix/
// ParticleLightSprites.h) and their lights come from its newest block.
// It is kept apart from LightLimitFix.cpp so the clustered light code stays readable.

#include "Features/LightLimitFix.h"

#include "Features/DrawcallLimitFix/Integrations/LightLimitFix/ParticleLightSprites.h"
#include "Features/Effects11.h"
#include "Features/LinearLighting.h"
#include "RenderGraph/Native/RenderScene.h"
#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationTrack.h"
#include "Snapshot/ShadowCameras.h"
#include "Utils/ColorSpace.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <numbers>

namespace
{
	struct VertexColor
	{
		std::uint8_t data[4];
	};

	bool TryGetAlphaWeightedVertexColor(const std::uint8_t* a_rawVertexData, std::uint32_t a_vertexSize, std::uint32_t a_colorOffset, std::uint32_t a_vertexCount, RE::NiColorA& a_outVertexColor)
	{
		if (!a_rawVertexData || a_vertexSize < sizeof(VertexColor) || a_vertexCount == 0)
			return false;
		if (a_colorOffset > (a_vertexSize - sizeof(VertexColor)))
			return false;

		float weightedR = 0.f, weightedG = 0.f, weightedB = 0.f;
		float totalAlpha = 0.f;
		std::uint8_t maxAlpha = 0;

		for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
			const auto byteOffset = static_cast<std::size_t>(a_vertexSize) * v + a_colorOffset;
			const auto* vertex = reinterpret_cast<const VertexColor*>(a_rawVertexData + byteOffset);
			const float alpha = vertex->data[3];
			float color[]{ vertex->data[0] / 255.0f, vertex->data[1] / 255.0f, vertex->data[2] / 255.0f };
			globals::features::linearLighting.SRGBToWorking(color);
			weightedR += color[0] * alpha;
			weightedG += color[1] * alpha;
			weightedB += color[2] * alpha;
			totalAlpha += alpha;
			if (vertex->data[3] > maxAlpha)
				maxAlpha = vertex->data[3];
		}

		if (totalAlpha == 0.f)
			return false;

		a_outVertexColor = { weightedR / totalAlpha, weightedG / totalAlpha, weightedB / totalAlpha, maxAlpha / 255.0f };
		return true;
	}

	std::optional<std::string> GetLowercaseStem(const char* a_path)
	{
		std::filesystem::path p(a_path);
		auto stem = p.stem().string();
		if (stem.empty())
			return std::nullopt;
		std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return stem;
	}
}

const LightLimitFix::ParticleLightConfig* LightLimitFix::ParticleLightConfigStore::Find(std::string_view a_texturePath) const
{
	if (const auto folder = a_texturePath.find_last_of("\\/"); folder != std::string_view::npos)
		a_texturePath.remove_prefix(folder + 1);
	// A leading dot starts a name, as in std::filesystem's stem.
	if (const auto dot = a_texturePath.find_last_of('.'); dot != std::string_view::npos && dot != 0)
		a_texturePath = a_texturePath.substr(0, dot);
	if (a_texturePath.empty())
		return nullptr;
	std::string stem(a_texturePath);
	std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	const auto it = configs.find(stem);
	return it != configs.end() ? &it->second : nullptr;
}

void LightLimitFix::ParticleLightConfigStore::Load()
{
	configs.clear();

	configs["default"] = ParticleLightConfig{};
	logger::info("[LLF] Particle lights config conflict policy: first-win");

	if (std::filesystem::exists("Data\\ParticleLights")) {
		logger::info("[LLF] Loading particle lights configs");

		auto iniFiles = clib_util::distribution::get_configs("Data\\ParticleLights", "", ".ini");
		std::sort(iniFiles.begin(), iniFiles.end());

		if (iniFiles.empty()) {
			logger::warn("[LLF] No .ini files in Data\\ParticleLights");
			return;
		}

		logger::info("[LLF] {} matching inis found", iniFiles.size());

		for (auto& path : iniFiles) {
			logger::info("[LLF] loading ini: {}", path);

			CSimpleIniA ini;
			ini.SetUnicode();
			ini.SetMultiKey();

			if (const auto rc = ini.LoadFile(path.c_str()); rc < 0) {
				logger::error("\t\t[LLF] couldn't read INI");
				continue;
			}

			ParticleLightConfig data{};
			data.cull = ini.GetBoolValue("Light", "Cull", false);

			const auto filename = GetLowercaseStem(path.c_str());
			if (!filename)
				continue;

			if (configs.contains(*filename)) {
				logger::warn("[LLF] Duplicate config '{}'; keeping first, ignoring {}", *filename, path);
				continue;
			}

			logger::debug("[LLF] Inserting {}", *filename);
			configs.emplace(*filename, data);
		}
	}
}

LightLimitFix::VertexColorCacheEntry LightLimitFix::GetParticleLightConfig(const RE::BSRenderPass* a_pass)
{
	if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return {};

	if (!settings.EnableParticleLights)
		return {};

	auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
	                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
	                          nullptr;
	if (!shaderProperty || shaderProperty->lightData)
		return {};

	auto material = static_cast<RE::BSEffectShaderMaterial*>(shaderProperty->GetMaterial());
	if (!material)
		return {};

	auto parent = a_pass->geometry->parent;
	if (!parent || parent->GetRTTI() != globals::rtti::NiBillboardNodeRTTI.get())
		return {};

	auto* node = a_pass->geometry;
	auto& linearLighting = globals::features::linearLighting;
	const bool colorManagementEnabled = linearLighting.IsLinearLightingActive();
	const bool acesCgEnabled = colorManagementEnabled && linearLighting.IsACEScgActive();

	{
		std::shared_lock lock{ particleLightsMutex };
		auto it = vertexColorCache.find(node);
		if (it != vertexColorCache.end() &&
			(!it->second.valid || (it->second.colorManagementEnabled == colorManagementEnabled && it->second.acescgEnabled == acesCgEnabled))) {
			return it->second;
		}
	}

	auto cacheInvalid = [&](RE::BSGeometry* a_node) {
		VertexColorCacheEntry invalid{};
		invalid.valid = false;
		std::unique_lock lock{ particleLightsMutex };
		vertexColorCache[a_node] = invalid;
		return invalid;
	};

	const auto* found = FindParticleLightConfig(material->sourceTexturePath.c_str());
	if (!found)
		return cacheInvalid(node);

	const ParticleLightConfig config = *found;

	VertexColorCacheEntry entry{};
	entry.valid = true;
	entry.colorManagementEnabled = colorManagementEnabled;
	entry.acescgEnabled = acesCgEnabled;
	entry.config = config;
	entry.baseColor = { 1, 1, 1, 1 };
	if (auto rendererData = a_pass->geometry->GetGeometryRuntimeData().rendererData) {
		if (auto triShape = a_pass->geometry->AsTriShape()) {
			const std::uint32_t vertexSize = rendererData->vertexDesc.GetSize();
			if (rendererData->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_COLORS) && rendererData->rawVertexData && vertexSize > 0u) {
				const std::uint32_t offset = rendererData->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_COLOR);
				const std::uint32_t vertexCount = static_cast<std::uint32_t>(triShape->GetTrishapeRuntimeData().vertexCount);

				RE::NiColorA weightedVC{};
				if (TryGetAlphaWeightedVertexColor(rendererData->rawVertexData, vertexSize, offset, vertexCount, weightedVC)) {
					entry.baseColor.red *= weightedVC.red;
					entry.baseColor.green *= weightedVC.green;
					entry.baseColor.blue *= weightedVC.blue;
					if (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexAlpha))
						entry.baseColor.alpha *= weightedVC.alpha;
				}
			}
		}
	}

	{
		std::unique_lock lock{ particleLightsMutex };
		vertexColorCache[node] = entry;
	}
	return entry;
}

bool LightLimitFix::QueueParticleLight(const RE::BSRenderPass* a_pass, VertexColorCacheEntry& a_reference)
{
	if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return false;

	auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
	                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
	                          nullptr;
	if (!shaderProperty)
		return false;

	auto material = static_cast<RE::BSEffectShaderMaterial*>(shaderProperty->GetMaterial());
	if (!material)
		return false;

	RE::NiColorA color = a_reference.baseColor;
	auto materialColor = globals::features::linearLighting.SRGBToWorking({ material->baseColor.red, material->baseColor.green, material->baseColor.blue });
	color.red *= materialColor.red * material->baseColorScale;
	color.green *= materialColor.green * material->baseColorScale;
	color.blue *= materialColor.blue * material->baseColorScale;

	if (auto emittance = shaderProperty->emittanceColor) {
		auto emittanceColor = globals::features::linearLighting.SRGBToWorking(*emittance);
		color.red *= emittanceColor.red;
		color.green *= emittanceColor.green;
		color.blue *= emittanceColor.blue;
	}

	ResolvedParticleLight resolved;
	resolved.position = a_pass->geometry->world.translate;
	resolved.color = color;
	resolved.radius = a_pass->geometry->worldBound.radius;

	std::unique_lock lock{ particleLightsMutex };
	queuedParticleLights.push_back(resolved);

	return true;
}

bool LightLimitFix::ShouldSkipRenderPass(const RE::BSRenderPass* a_pass)
{
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if (!settings.EnableParticleLights || !a_pass || !a_pass->geometry || !a_pass->shaderProperty ||
		!a_pass->shaderProperty->flags.all(Flag::kSoftEffect, Flag::kZBufferTest))
		return false;

	return ShouldCullParticleLight(a_pass);
}

bool LightLimitFix::ShouldCullParticleLight(const RE::BSRenderPass* a_pass)
{
	auto* alphaProperty = static_cast<RE::NiAlphaProperty*>(a_pass->geometry->GetGeometryRuntimeData().alphaProperty.get());
	if (!alphaProperty || alphaProperty->alphaFlags != 4109)
		return false;

	auto reference = GetParticleLightConfig(a_pass);
	if (!reference.valid || !QueueParticleLight(a_pass, reference))
		return false;
	return settings.EnableParticleLightsCulling && reference.config.cull;
}

void LightLimitFix::AddParticleLightsToBuffer(eastl::vector<LightData>& a_lightsData)
{
	particleLightCount = 0;
	if (!settings.EnableParticleLights)
		return;
	if (RenderGraph::Engine::Native::Scene::Current().valid) {
		AddSpriteLightsToBuffer(a_lightsData);
		return;
	}

	std::unique_lock lock{ particleLightsMutex };

	currentParticleLights.clear();
	std::swap(currentParticleLights, queuedParticleLights);

	for (const auto& light : currentParticleLights)
		AddParticleLight(light, a_lightsData);
}

void LightLimitFix::AddParticleLight(const ResolvedParticleLight& a_light, eastl::vector<LightData>& a_lightsData)
{
	if (a_lightsData.size() >= MAX_LIGHTS)
		return;

	LightData light{};
	constexpr float invPI = 1.f / std::numbers::pi_v<float>;
	light.color.x = a_light.color.red;
	light.color.y = a_light.color.green;
	light.color.z = a_light.color.blue;

	auto& effects11 = globals::features::effects11;
	if (effects11.enableEffect)
		effects11.OverridePointLightColor(light.color);

	light.color *= invPI * a_light.color.alpha;

	light.radius = a_light.radius * 0.5f;

	light.lightFlags.set(LightFlags::Simple);
	SetLightPosition(light, a_light.position);

	float distance = (light.positionWS.data.x * light.positionWS.data.x) +
	                 (light.positionWS.data.y * light.positionWS.data.y) +
	                 (light.positionWS.data.z * light.positionWS.data.z) -
	                 (light.radius * light.radius);

	light.fade = GetLightLODDimmer(distance);
	if ((light.color.x + light.color.y + light.color.z) * light.fade > 1e-4 && light.radius > 1e-4) {
		light.invRadius = 1.f / light.radius;
		a_lightsData.push_back(light);
		particleLightCount++;
	}
}

void LightLimitFix::AddSpriteLightsToBuffer(eastl::vector<LightData>& a_lightsData)
{
	namespace Sprites = DCLF::Integrations::LightLimitFix::ParticleSprites;
	namespace Clocks = Snapshot::PresentationClock;
	// The newest complete block. A render that repeats a snapshot finds the same one and blends on; one that comes after several
	// updates finds the last of them.
	const auto block = Sprites::Newest();
	if (!block)
		return;

	// The sprites' positions, blended to the render's presentation time as the scene's lights are (LLFDetail::SyncLightTrack).
	static Snapshot::PresentationTrack track;
	const auto keyOf = [](const Sprites::Light& a_light) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_light.geometry)); };
	const auto& view = Snapshot::FrameCamera::View();
	bool blend = false;
	if (Clocks::Available() && Snapshot::FrameCamera::Owned()) {
		track.BeginRender(Clocks::Current());
		blend = Clocks::Current().enabled;
		if (blend && track.BeginFeed(block->id + 1)) {
			for (const auto& light : block->lights)
				track.Feed(keyOf(light), static_cast<Clocks::Clock>(light.clock), block->times[light.clock], light.position);
			track.EndFeed();
		}
	}

	DCLF::ShadowCameras::Planes planes{};
	SceneRenderer::PlacementRows::Viewer viewer{};
	if (view.valid) {
		RE::NiTransform world;
		world.rotate = view.rotation;
		world.translate = view.position;
		world.scale = 1.0f;
		DCLF::ShadowCameras::FrustumPlanes(view.frustum, world, planes);
		viewer = SceneRenderer::PlacementRows::Viewer::Of(view.rotation, view.position);
	}

	const auto& linearLighting = globals::features::linearLighting;
	const bool linear = linearLighting.IsLinearLightingActive();
	static std::vector<std::array<float, 4>> turnRows;
	static std::vector<float> palette;
	for (const auto& sprite : block->lights) {
		std::array<float, 3> place = sprite.position;
		if (std::array<float, 3> drawn{}; blend && track.Evaluate(keyOf(sprite), drawn))
			place = drawn;

		ResolvedParticleLight resolved;
		resolved.radius = sprite.radius;
		if (sprite.turn && view.valid) {
			namespace Rows = SceneRenderer::PlacementRows;
			turnRows.assign(sprite.turn->begin(), sprite.turn->begin() + Rows::TurnBlendedRows(*sprite.turn));
			for (std::size_t c = 0; c < 3; ++c)
				turnRows[c][3] = place[c];
			palette.resize(std::size_t(Rows::TurnPaletteRows(*sprite.turn)) * 4);
			float world[12], bound[4];
			Rows::TurnTo(*sprite.turn, turnRows.front().data(), viewer, world, bound, palette.data());
			place = { world[3], world[7], world[11] };
			resolved.radius = bound[3];
		}
		resolved.position = { place[0], place[1], place[2] };

		// A light whose sphere is out of the drawn view lights nothing in it, and would only take a place from one that does.
		const float centre[3]{ place[0], place[1], place[2] };
		if (planes.mask && !DCLF::ShadowCameras::SphereInside(centre, resolved.radius * 0.5f, planes))
			continue;

		auto tint = linear ? sprite.tint.linear : sprite.tint.encoded;
		if (linear && sprite.tint.tinted && linearLighting.IsACEScgActive())
			Util::ColorSpace::SRGBGamutToAP1(tint.data());
		const auto base = linearLighting.SRGBToWorking(RE::NiColor{ sprite.baseColour[0], sprite.baseColour[1], sprite.baseColour[2] });
		const auto emittance = linearLighting.SRGBToWorking(RE::NiColor{ sprite.emittance[0], sprite.emittance[1], sprite.emittance[2] });
		resolved.color = {
			tint[0] * base.red * sprite.baseScale * emittance.red,
			tint[1] * base.green * sprite.baseScale * emittance.green,
			tint[2] * base.blue * sprite.baseScale * emittance.blue,
			sprite.tint.alpha
		};
		AddParticleLight(resolved, a_lightsData);
	}
}

void LightLimitFix::Hooks::BSGeometry_Destroy::thunk(RE::BSGeometry* This)
{
	{
		std::unique_lock lock{ globals::features::lightLimitFix.particleLightsMutex };
		globals::features::lightLimitFix.vertexColorCache.erase(This);
	}
	func(This);
}
