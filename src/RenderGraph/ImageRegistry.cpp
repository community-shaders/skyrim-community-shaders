// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/ImageRegistry.h"

#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/HostHooks.h"
#include "RenderGraph/RenderGraphRuntime.h"

namespace RenderGraph::ImageRegistry
{
	namespace
	{
		org::services::host::ImageRegistry& Registry()
		{
			// Never destroyed, since twins and native records retire their resources during static destruction too.
			static auto* registry = new org::services::host::ImageRegistry(MakeHostHooks());
			return *registry;
		}
	}

	void Register(std::uint64_t a_image, Entry a_entry)
	{
		Registry().Register(a_image, std::move(a_entry));
	}

	void SetSlot(const org::Resource* a_resource, std::shared_ptr<org::VersionedTexture> a_slot)
	{
		Registry().SetSlot(a_resource, std::move(a_slot));
	}

	std::optional<Entry> Find(std::uint64_t a_image)
	{
		return Registry().Find(a_image);
	}

	std::optional<Entry> Find(const IUnknown* a_d3d11)
	{
		if (!a_d3d11)
			return std::nullopt;
		DxvkOrgInteropResourceInfo info{};
		if (!RenderGraphRuntime::Get().DescribeResource(const_cast<IUnknown*>(a_d3d11), info) || info.kind != DXVK_ORG_INTEROP_RESOURCE_IMAGE)
			return std::nullopt;
		return Find(reinterpret_cast<std::uint64_t>(info.image.image));
	}

	bool Rekey(std::uint64_t a_old, std::uint64_t a_new)
	{
		return Registry().Rekey(a_old, a_new);
	}

	std::size_t RekeyAll(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& a_moves)
	{
		return Registry().RekeyAll(a_moves);
	}

	void Retire(const org::Resource* a_resource)
	{
		Registry().Retire(a_resource);
	}
}
