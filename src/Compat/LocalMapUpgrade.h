#pragma once

#include "Compat/LocalMapLook.h"

// Local Map Upgrade gives the local map colours, a round shape and a lowest opacity with pixel shaders in the game's ISLocalMap effect.
// CS reads the look the mod asks for and draws it with its own ISLocalMap.hlsl. The mod sends its look as two functions in an SKSE
// message, which other mods (a minimap) use to ask for a look of their own while they draw.

namespace Compat::LocalMapUpgrade
{
	/** @brief Main thread, at SKSE's kPostLoad after Detect. Nothing without the mod. */
	void Listen();

	/** @brief Whether the mod's message arrived. Main thread. */
	bool Heard();

	/** @brief Main thread: the look the mod asks for now, or the default. */
	LocalMapLook Read();

	/** @brief Main thread. The mod's settings page writes the file. */
	void ReadSettings();
}
