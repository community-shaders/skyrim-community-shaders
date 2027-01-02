#pragma once

#include <string>

namespace DCLF::Diagnostics
{
	/**
	 * @brief A capture's drawn-audit.txt: placement rows and palette bones that are not finite or lie outside any worldspace, exploded skins,
	 * and material textures that bind nothing. It reads CS's own copies only, so it is safe in users' captures. Render thread.
	 */
	std::string AuditDrawnValues();
}
