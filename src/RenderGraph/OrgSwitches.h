#pragma once

namespace RenderGraph
{
	/**
	 * @brief Gives ORG CS's switches, then installs ORG's GPU memory ledger if ORG_GPU_LEDGER asks for it and the build has it
	 * (CS_GPU_LEDGER), with its reports in CS's log folder. Call before a device is made: the ledger does not know resources made
	 * earlier. Later calls do nothing.
	 */
	void InstallOrgSwitches();
}
