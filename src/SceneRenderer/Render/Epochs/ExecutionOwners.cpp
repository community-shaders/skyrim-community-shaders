#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Epochs/ExecutionOwners.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/Runtime/ResourceCleanupQueue.h>

namespace SceneRenderer::Draws
{
	ExecutionOwners ExecutionOwners::Make()
	{
		ExecutionOwners owners;
		auto* host = RenderGraphRuntime::Get().Host();
		if (const auto cleanup = host ? org::host::ResourceCleanup(*host) : nullptr)
			owners.list = cleanup->Make<std::vector<std::shared_ptr<const void>>>();
		return owners;
	}

	void ExecutionOwners::AddPayload(const MainPayload& a_payload)
	{
		list->insert(list->end(), a_payload.body->bindingOwners.begin(), a_payload.body->bindingOwners.end());
	}

	void ExecutionOwners::Seal(SceneBuffers* a_scene)
	{
		if (a_scene)
			Add(a_scene->content.Snapshot([](std::vector<std::shared_ptr<const void>> a_owners) { return DCLF::GpuTextures::Get().Seal(std::move(a_owners)); }));
	}
}
