#pragma once

/**
 * @brief A record of what the engine shows of each cell near the player: the loaded cell, and the LOD that covers it.
 *
 * With CS_LOD_COVERAGE=1, lod-coverage.csv in the run folder gets a row for a cell whenever one of its values changed in a terrain
 * manager update. It works in every mode, also without DCLF, so the engine's own handover between LOD and loaded cells can be compared
 * with DCLF's. tools/cs-test/lodcoverage.py reads it.
 */
namespace Testing
{
	/** @brief Installs the terrain manager hook when the switch asks for it. */
	void InstallLodCoverage();
}
