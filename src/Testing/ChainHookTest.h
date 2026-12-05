#pragma once

namespace Testing::ChainHookTest
{
	/**
	* @brief CS_TEST_CHAIN_HOOK=1: stand-ins for another plugin's hooks, written before CS's own at one site of each chainable kind
	* (a chained call, a skipping call, a skipping vtable slot, a skipping detour). Their call counts go in the exit report. Test builds
	* only; does nothing in Release. Call it at plugin load, before the engine jobs' install.
	*/
	void Install();
}
