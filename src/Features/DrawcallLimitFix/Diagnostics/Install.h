#pragma once

namespace DCLF::Diagnostics
{
	/** @brief Registers the observers this run's switches ask for and installs their engine hooks. Once, at PostPostLoad, before DCLF's threads start. */
	void Install();
}
