#pragma once

namespace RenderGraph
{
	/** @brief Gives ORG CS's switches and installs its GPU memory ledger if asked for (ORG_GPU_LEDGER, CS_GPU_LEDGER builds). Call before a
	*  device is made: the ledger misses earlier resources. */
	void InstallGraphSwitches();
}
