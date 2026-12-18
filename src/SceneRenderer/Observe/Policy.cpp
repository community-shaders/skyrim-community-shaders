// Policy's answers, derived from the run's Observation. Any thread, since Observe() is immutable.
#include "SceneRenderer/Observe/Policy.h"

#include "SceneRenderer/Observe/Observation.h"

namespace DCLF::Policy
{
	bool ValidateTrackedSlice()
	{
		// Safety net for missed detaches.
		return Diagnostics::Observe().parity;
	}

	bool NeutraliseDanglingSlots(bool a_slotsFreed, std::uint64_t a_pass)
	{
		// The normal path trusts the reference counts.
		return Diagnostics::Observe().parity && (a_slotsFreed || Diagnostics::ParityDue(a_pass));
	}
}
