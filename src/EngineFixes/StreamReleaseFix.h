#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps mods from releasing a game file stream twice.
 *
 * The engine's destructor of BSResourceNiBinaryStream closes and releases the stream and leaves the pointer set. In CommonLib versions that
 * don't clear it, the smart pointer member then releases it again, which subtracts 0x1000 from a dword in freed game heap memory and can free
 * the stream twice. CS's own CommonLib clears it, but other SKSE plugins are built with such versions. The fix clears the pointer after the
 * engine's destructor.
 */
struct StreamReleaseFix : EngineFix
{
	std::string GetName() override { return "Stream Release Fix"; }

	Result Install() override;
};
