// What the material features read of a menu model's Lighting draw (LIGHTING_ORG_FEATURES): the frame textures that keep their last
// world frame's content, Advanced Skin's per-geometry material and True PBR's material object.

#include <DirectXTex.h>

#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/AdvancedSkin.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/Skin.h"
#include "Features/Skylighting.h"
#include "Globals.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Snapshot/CoreFrame.h"
#include "TruePBR.h"
#include "Utils/Logging.h"

#include <cstring>
#include <memory>
#include <string>
#include <utility>

namespace DCLF::Features::MenuViews::Scenes::Native
{
	namespace
	{
		static_assert(sizeof(LightingFeatureConstants::skinPerGeometry) == sizeof(float4) && sizeof(LightingFeatureConstants::skinMaterialFlags) == sizeof(float4));
		static_assert(sizeof(LightingFeatureConstants::skinProfile) == sizeof(Skin::SkinData));
		static_assert(sizeof(LightingFeatureConstants::materialObject) == sizeof(::TruePBR::HybridMaterial));

		constexpr Kind FeatureTextureKind(std::uint32_t a_register)
		{
			return a_register == 30 || a_register == 31 || a_register == 78 || a_register == 79 ? Kind::Cube : Kind::Texture2D;
		}

		/** @brief The run's index of each of kLightingFeatureRegisters. A texture that is absent, or holds nothing yet, is a null view. */
		void ResolveFeatureTextures(Run& a_run)
		{
			std::array<std::uint32_t, kLightingFeatureRegisters.size()> indices{};
			for (std::size_t i = 0; i < indices.size(); ++i) {
				const std::uint32_t declared = kLightingFeatureRegisters[i];
				const Kind kind = FeatureTextureKind(declared);
				// A model has no skylighting, so nothing takes the sky out of the reflections cubemap for it. Without a sky it reads the
				// environment one, as Dynamic Cubemaps does where Skylighting is on.
				const std::uint32_t from = declared == 30 && globals::features::skylighting.loaded && Snapshot::Core().noSky ? 31u : declared;
				const auto id = Family::HeaderId(from);
				if (!id.empty()) {
					const auto read = SceneDraws::Clients().ReadPublished(id, indices[i], a_run.view);
					if (read == Family::InputResult::Graph)
						continue;
					static Util::ReasonLog s_unread("[DCLF] menu scenes: a feature's texture reads as black", spdlog::level::warn);
					s_unread.Report(std::format("t{}, '{}': {}", from, id, Family::ReasonOf(read)));
				}
				indices[i] = GpuTextures::Get().NullIndex(kind);
			}
			a_run.featureTextures = indices;
		}

		/** @brief Advanced Skin's b7, textures and sampler. */
		void FillSkin(const RE::BSGeometry& a_geometry, bool a_layer, Run& a_run, LightingFeatureConstants& a_out)
		{
			auto& skin = globals::features::skin;
			if (!skin.loaded)
				return;
			auto* geometry = const_cast<RE::BSGeometry*>(&a_geometry);
			auto* property = const_cast<RE::BSShaderProperty*>(a_layer ? LayerPropertyOf(a_geometry) : a_geometry.GetGeometryRuntimeData().shaderProperty.get());
			auto material = skin.ResolveMaterial(*Skin::ReadSurface(*geometry, property));
			// The order of views is t71, t74, t72. A texture that is not usable yet is left out with its flag.
			for (std::size_t i = 0; i < material.textures.size(); ++i) {
				std::uint32_t index = GpuTextures::kInvalid;
				const auto tag = GpuTextures::Tag(GpuTextures::Source::FrameSlot, DCLF::Integrations::AdvancedSkin::kMaterialTextureRegisters[i]);
				if (auto* view = material.View(i); view && Family::SlotTexture(view, Kind::Texture2D, tag, index, a_run.owners) == Family::SlotResult::Ok &&
												   index != GpuTextures::kInvalid) {
					a_out.skinResources[i] = index;
					continue;
				}
				if (i == 0)
					material.materialFlags.x = 0.0f;
				else if (i == 1)
					material.materialFlags.y = 0.0f;
				else
					material.profile.skinDetailParams.w = 0.0f;
			}
			float4 wetness{ 0.0f, 0.0f, 0.0f, 0.0f };
			if (material.previewWetness)
				wetness.x = *material.previewWetness;
			else if (a_geometry.GetGeometryRuntimeData().skinInstance)
				wetness = skin.GetWetness(geometry);
			std::memcpy(a_out.skinPerGeometry, &wetness, sizeof(a_out.skinPerGeometry));
			std::memcpy(a_out.skinMaterialFlags, &material.materialFlags, sizeof(a_out.skinMaterialFlags));
			std::memcpy(a_out.skinProfile, &material.profile, sizeof(a_out.skinProfile));
			std::shared_ptr<const void> owner;
			a_out.skinResources[3] = DCLF::Integrations::AdvancedSkin::DetailSamplerIndex(owner);
			a_run.owners.push_back(std::move(owner));
		}
	}

	const char* FillLightingFeatures(const RE::BSGeometry& a_geometry, bool a_layer, std::optional<std::uint32_t> a_materialObject, const LightingSceneConstants& a_constants, Run& a_run,
		LightingFeatureConstants& a_out)
	{
		a_out = {};
		if (!a_run.featureTextures)
			ResolveFeatureTextures(a_run);
		std::memcpy(a_out.cubemapTextures, a_run.featureTextures->data(), sizeof(a_out.cubemapTextures));
		std::memcpy(a_out.materialTextures, a_run.featureTextures->data() + std::size(a_out.cubemapTextures), sizeof(a_out.materialTextures));

		for (std::uint32_t i = 0; i < 3; ++i)
			a_out.skinResources[i] = a_constants.nullTexture;
		a_out.skinResources[3] = a_constants.samplers[0];
		FillSkin(a_geometry, a_layer, a_run, a_out);

		if (a_materialObject) {
			const auto rows = globals::features::truePBR.hybridMaterials.load();
			if (!rows || *a_materialObject >= rows->size())
				return "its material object has no values";
			std::memcpy(a_out.materialObject, &(*rows)[*a_materialObject], sizeof(a_out.materialObject));
		}
		return nullptr;
	}
}
