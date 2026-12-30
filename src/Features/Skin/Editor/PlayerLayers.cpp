#include "PlayerLayers.h"

#include "../Runtime/Surfaces.h"

#include <cmath>

namespace SkinEditor
{
	void ReadFaceTints(RE::PlayerCharacter& a_player, PlayerLayers& a_layers)
	{
		// The active tint list replaces the base list. Never append both or reorder the masks.
		const auto read = [&](const auto& data) {
			const auto& masks = data.overlayTintMasks ? *data.overlayTintMasks : data.tintMasks;
			std::map<uint32_t, size_t> indices;
			for (const auto* mask : masks) {
				if (!mask)
					continue;
				const auto type = mask->type.underlying();
				const auto index = indices[type]++;  // Hidden slots still count when identifying later masks.
				if (!mask->texture || !std::isfinite(mask->alpha) || mask->alpha <= 0)
					continue;
				const auto* name = mask->texture->textureName.c_str();
				auto path = SkinMaterials::TextureKey(name ? name : "");
				if (path.empty())
					continue;
				const auto& color = mask->color;
				SkinMaterials::Overlay layer{ std::move(path), { color.red / 255.f, color.green / 255.f, color.blue / 255.f }, std::min(mask->alpha, 1.f) };
				a_layers.push_back({ std::format("Tint/{}/{}", type, index), std::move(layer), mask->type.get() });
			}
		};
		if (const auto* vr = a_player.GetVRPlayerRuntimeData())
			read(*vr);
#ifndef EXCLUSIVE_SKYRIM_VR
		else
			read(a_player.GetPlayerRuntimeData());
#endif
	}

	void ReadOverlay(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property, PlayerLayers& a_layers)
	{
		// IsRaceMenuOverlay has already checked the node name and lighting material.
		const auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_property->material);
		if (!std::isfinite(material->materialAlpha) || material->materialAlpha <= 0)
			return;
		auto path = SkinSurfaces::DiffuseKey(a_property);
		if (path.empty() || path == "textures/actors/character/overlays/default.dds")
			return;
		const std::string_view slot = a_geometry->name.c_str();
		if (std::ranges::find(a_layers, slot, &PlayerLayer::slot) != a_layers.end())
			return;  // The same slot can appear in first and third person.
		SkinMaterials::Overlay layer{ std::move(path) };
		layer.opacity = std::min(material->materialAlpha, 1.f);
		if (material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGenRGBTint) {
			const auto& color = static_cast<const RE::BSLightingShaderMaterialFacegenTint*>(material)->tintColor;
			layer.color = { color.red, color.green, color.blue };
			for (auto& channel : layer.color)
				channel = std::isfinite(channel) ? std::clamp(channel, 0.f, 1.f) : 1.f;
		}
		a_layers.push_back({ std::string(slot), std::move(layer), std::nullopt });
	}

	const char* FaceTintLabel(RE::TintMask::Type a_type)
	{
		using enum RE::TintMask::Type;
		switch (a_type) {
		case kFrekles:
			return T("feature.skin.tint_freckles", "Freckles");
		case kLips:
			return T("feature.skin.tint_lips", "Lips");
		case kCheeks:
			return T("feature.skin.tint_cheeks", "Cheeks");
		case kEyeliner:
			return T("feature.skin.tint_eyeliner", "Eyeliner");
		case kUpperEyeSocket:
			return T("feature.skin.tint_upper_eye", "Upper eye socket");
		case kLowerEyeSocket:
			return T("feature.skin.tint_lower_eye", "Lower eye socket");
		case kSkinTone:
			return T("feature.skin.tint_skin_tone", "Skin tone");
		case kWarPaint:
			return T("feature.skin.tint_war_paint", "War paint");
		case kFrownLines:
			return T("feature.skin.tint_frown_lines", "Frown lines");
		case kLowerCheeks:
			return T("feature.skin.tint_lower_cheeks", "Lower cheeks");
		case kNose:
			return T("feature.skin.tint_nose", "Nose");
		case kChin:
			return T("feature.skin.tint_chin", "Chin");
		case kNeck:
			return T("feature.skin.tint_neck", "Neck");
		case kForehead:
			return T("feature.skin.tint_forehead", "Forehead");
		case kDirt:
			return T("feature.skin.tint_dirt", "Dirt");
		default:
			return T("feature.skin.other_part", "Other");
		}
	}
}
