// The run's Observation, read from the switches once on first use.
#include "SceneRenderer/Observe/Observation.h"

#include "Utils/Switches.h"

namespace DCLF::Diagnostics
{
	namespace
	{
		Observation Read()
		{
			Observation o;
			o.parity = ::Switches::On("CS_DCLF_PARITY");
			o.stats = ::Switches::On("CS_DCLF_STATS");
			o.releaseGuard = ::Switches::On("CS_DCLF_RELEASE_GUARD");
			return o;
		}
	}

	const Observation& Observe()
	{
		static const Observation observation = Read();
		return observation;
	}
}
