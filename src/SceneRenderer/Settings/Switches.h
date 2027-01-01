#pragma once

#include <string>

namespace SceneRenderer
{
	// What the log and the captures say of DCLF's switches: the CS_DCLF* rows of the switch table (src/Utils/SwitchTable.h).

	/** @brief Any parity or diagnostic switch other than the shader build's is set to something but 0. Sets the report pace. */
	bool AnyObserverSwitch();

	/** @brief NAME=value for the startup log. A name that is set but in no table is listed as unknown, so a typo never silently does nothing. */
	std::string SwitchSummary();

	/** @brief NAME=value or empty. The startup log names a reduced run, so a measurement cannot silently leave a feature out. */
	std::string ReducedFeatures();
}
