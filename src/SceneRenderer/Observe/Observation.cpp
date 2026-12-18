// The run's Observation, read from the switches once on first use.
#include "SceneRenderer/Observe/Observation.h"

#include "SceneRenderer/Settings/Switches.h"

namespace DCLF::Diagnostics
{
	namespace
	{
		Observation Read()
		{
			Observation o;
			o.parity = SceneRenderer::SwitchEnabled(SceneRenderer::Switch::Parity);
			o.stats = SceneRenderer::SwitchEnabled(SceneRenderer::Switch::Stats);
			o.passStats = SceneRenderer::SwitchEnabled(SceneRenderer::Switch::PassStats);
			o.profile = SceneRenderer::SwitchEnabled(SceneRenderer::Switch::Profile);
			o.releaseGuard = SceneRenderer::SwitchEnabled(SceneRenderer::Switch::ReleaseGuard);
			o.lifetimeCheck = SceneRenderer::SwitchEnabled(SceneRenderer::Switch::LifetimeCheck);
			return o;
		}
	}

	const Observation& Observe()
	{
		static const Observation observation = Read();
		return observation;
	}
}
