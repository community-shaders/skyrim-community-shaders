// The registered commit hooks' calls.

#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/Registry.h"

namespace SceneRenderer::Extensions
{
	void RunCommitHooks(const Api::CommitContext& a_commit)
	{
		for (const auto& hook : RegisteredCommitHooks()) {
			ZoneTransientN(hookZone, hook.name.data(), TracyIsConnected);  // the names are literals
			hook.commit(a_commit);
		}
	}
}
