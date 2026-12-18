#include "Utils/UProfWindow.h"

#if !defined(CS_RELEASE_PROFILE)
#	include "Utils/Switches.h"
#endif

namespace UProfWindow
{
	void Install()
	{
#if !defined(CS_RELEASE_PROFILE)
		basic_telemetry::uprof::Install(Switches::List("CS_UPROF_WINDOW"), [](std::string_view a_message) noexcept {
			try {
				logger::info("{}", a_message);
			} catch (...) {
			}
		});
#endif
	}
}
