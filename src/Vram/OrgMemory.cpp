// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Vram/OrgMemory.h"

#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/Switches.h"

#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Host/HostAccess.h>

namespace Vram::Org
{
	bool Selected()
	{
		// Native mode has no DXVK memory snapshot: BasicRHI's heaps are the only source there.
		static const bool selected = RenderGraph::Engine::Native::Requested() || Switches::EqualsNoCase("CS_ORG_VRAM_SOURCE", "org");
		return selected;
	}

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
