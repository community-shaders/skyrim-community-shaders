#pragma once

#include <string>
#include <string_view>

/** @brief Owners from resource names, for VRAM attribution. The prefixes are not always a feature's short name ("SSGI", "LLF"), so they go
*  through an alias table. */
namespace Vram
{
	/** @brief "SSGI::Radiance" -> "CS/ScreenSpaceGI"; empty for a name without a prefix. */
	std::string OwnerFromD3DName(std::string_view a_name);

	/** @brief "cs.dclf.grass-instances" -> "CS/DrawcallLimitFix", "org.staged-uploads" -> "ORG/Internal", "Engine::TriShape VB" ->
	*  "Game/Engine/TriShape"; else empty. */
	std::string OwnerFromResourceName(std::string_view a_name);

	/** @brief "Game/Textures/landscape" for a texture in that folder. The string lives as long as the process. Any thread. */
	const char* GameTextureOwner(std::string_view a_path);
}
