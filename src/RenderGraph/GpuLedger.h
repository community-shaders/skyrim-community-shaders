#pragma once

namespace RenderGraph
{
	/**
	 * @brief Sets ORG's switch source and installs ORG's GPU memory ledger (ORG_GPU_LEDGER, default 1) as BasicRHI's memory tap,
	 * with reports in CS's log folder. Call before a device is made: resources made earlier are unknown to the ledger. Later calls
	 * do nothing.
	 */
	void InstallGpuLedger();
}
