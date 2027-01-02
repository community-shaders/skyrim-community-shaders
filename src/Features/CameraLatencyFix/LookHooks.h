#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
* @brief The state of Camera Latency Fix's hooks, for the diagnostic capture (late-look.txt's [hooks] section): whether each is still CS's,
* who took it over, and what it calls on to.
*/
namespace CameraLatency::LookHooks
{
	struct OwnHook
	{
		std::string_view name;
		std::uintptr_t site = 0;  // the vtable slot's address, or the rel32 CALL or JMP written
		bool slot = false;        // a vtable slot (else a rel32 branch)
		std::uintptr_t next = 0;  // what the hook calls on to
	};

	/** @brief The report's lines. Any thread, after the hooks are installed. */
	std::vector<std::string> Lines();
}
