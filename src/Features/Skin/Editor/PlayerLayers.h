#pragma once

#include "../Material/Material.h"

#include <map>

namespace SkinEditor
{
	struct PlayerLayer
	{
		std::string slot;
		SkinMaterials::Overlay original;
		std::optional<RE::TintMask::Type> tint;
	};
	using PlayerLayers = std::vector<PlayerLayer>;

	void ReadFaceTints(RE::PlayerCharacter& a_player, PlayerLayers& a_layers);
	void ReadOverlay(RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property, PlayerLayers& a_layers);
	const char* FaceTintLabel(RE::TintMask::Type a_type);
	void DrawPlayerLayers(const PlayerLayers& a_layers, std::map<std::string, SkinMaterials::Overlay>& a_overrides);
}
