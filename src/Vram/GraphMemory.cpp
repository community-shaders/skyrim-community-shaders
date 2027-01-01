
#include "Vram/GraphMemory.h"

#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Host/HostAccess.h>

namespace Vram::GraphMemory
{
	std::string OwnerPath(std::string_view a_label)
	{
		return a_label.empty() ? std::string("ORG/Allocator") : std::string(a_label);
	}

	Heaps ReadHeaps()
	{
		auto& runtime = RenderGraphRuntime::Get();
		auto* host = runtime.IsActive() ? runtime.Host() : nullptr;
		return host ? org::services::memory::ReadDeviceHeaps(org::host::Device(*host)) : Heaps{};
	}

	std::vector<Owner> ReadOwners()
	{
		return RenderGraphRuntime::Get().IsActive() ? org::services::memory::ReadAllocationOwners() : std::vector<Owner>{};
	}

	std::uint64_t SpilledBytes()
	{
		return RenderGraphRuntime::Get().IsActive() ? org::services::memory::SpilledBytes() : 0;
	}
}
