// RenderGraphRuntime's resource interop: D3D11 resources described or tracked for the graph, and graph resources wrapped
// as D3D11 ones.
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraphRuntimeInternal.h"

bool RenderGraphRuntime::DescribeResource(IUnknown* a_object, DxvkOrgInteropResourceInfo& a_info)
{
	// Native mode: the images its device made (the back buffer, the native textures), described as DXVK would describe its own.
	if (impl && impl->native)
		return RenderGraph::Engine::Native::DescribeResource(a_object, a_info);
	// An engine field may hold a tripwire handle (CS_ORG_ENGINE_TARGET_HANDLES): DXVK describes the object it wraps.
	a_object = RenderGraph::Engine::Tripwire::UnwrapObject(a_object);
	if (!impl || !a_object)
		return false;
	a_info = {};
	a_info.version = DXVK_ORG_INTEROP_VERSION;
	const bool described = SUCCEEDED(impl->getResourceInfo(globals::d3d::device, a_object, &a_info));
	return described;
}

namespace
{
	/** @brief Unwraps tripwire handles in a batch for DXVK. Copies into a_scratch only when the batch holds a handle. */
	std::span<IUnknown* const> UnwrapBatch(std::span<IUnknown* const> a_objects, std::vector<IUnknown*>& a_scratch)
	{
		using RenderGraph::Engine::Tripwire::IsHandle;
		if (std::none_of(a_objects.begin(), a_objects.end(), [](IUnknown* a_object) { return a_object && IsHandle(a_object); }))
			return a_objects;
		a_scratch.assign(a_objects.begin(), a_objects.end());
		for (auto& object : a_scratch)
			object = RenderGraph::Engine::Tripwire::UnwrapObject(object);
		return a_scratch;
	}
}

bool RenderGraphRuntime::DescribeResources(std::span<IUnknown* const> a_objects, std::span<DxvkOrgInteropResourceInfo> a_infos, std::span<HRESULT> a_results)
{
	// Native mode: one at a time, from native mode's own records (no DXVK to ask).
	if (impl && impl->native) {
		if (a_infos.size() != a_objects.size() || a_results.size() != a_objects.size())
			return false;
		for (std::size_t i = 0; i < a_objects.size(); ++i)
			a_results[i] = RenderGraph::Engine::Native::DescribeResource(a_objects[i], a_infos[i]) ? S_OK : E_INVALIDARG;
		return true;
	}
	std::vector<IUnknown*> scratch;
	a_objects = UnwrapBatch(a_objects, scratch);
	if (!impl || a_infos.size() != a_objects.size() || a_results.size() != a_objects.size())
		return false;
	for (auto& info : a_infos) {
		info = {};
		info.version = DXVK_ORG_INTEROP_VERSION;
	}
	const bool described = SUCCEEDED(impl->getResourceInfos(globals::d3d::device, static_cast<UINT>(a_objects.size()), a_objects.data(), a_infos.data(), a_results.data()));
	return described;
}

bool RenderGraphRuntime::PinlessImports() const
{
	return impl && !impl->native;
}

bool RenderGraphRuntime::TrackResources(std::span<IUnknown* const> a_objects, std::span<DxvkOrgInteropTrackedResource> a_resources, std::span<HRESULT> a_results)
{
	std::vector<IUnknown*> scratch;
	a_objects = UnwrapBatch(a_objects, scratch);
	if (!PinlessImports() || a_resources.size() != a_objects.size() || a_results.size() != a_objects.size())
		return false;
	for (auto& resource : a_resources) {
		resource = {};
		resource.version = DXVK_ORG_TRACKED_RESOURCE_VERSION;
		resource.info.version = DXVK_ORG_INTEROP_VERSION;
	}
	const bool described = SUCCEEDED(impl->trackResources(globals::d3d::device, static_cast<UINT>(a_objects.size()), a_objects.data(), a_resources.data(), a_results.data()));
	return described;
}

void RenderGraphRuntime::UntrackResources(std::span<IUnknown* const> a_objects)
{
	std::vector<IUnknown*> scratch;
	a_objects = UnwrapBatch(a_objects, scratch);
	if (PinlessImports() && !a_objects.empty())
		impl->untrackResources(globals::d3d::device, static_cast<UINT>(a_objects.size()), a_objects.data());
}

winrt::com_ptr<ID3D11Buffer> RenderGraphRuntime::WrapBuffer(org::Resource& a_buffer, const D3D11_BUFFER_DESC& a_desc)
{
	winrt::com_ptr<ID3D11Buffer> result;
	if (!IsActive())
		return result;
	// The wrap names the native buffer, so the buffer never moves.
	RenderGraph::Relocation::Pin(a_buffer);
	// Native mode: a native buffer handle over the graph's buffer.
	if (impl->native)
		return RenderGraph::Engine::Native::WrapBuffer(a_buffer.GetAPIResource(), a_desc, a_buffer.GetName().c_str());
	rhi::VulkanResourceInfo info{};
	const auto api = a_buffer.GetAPIResource();
	if (!rhi::vulkan::get_resource_info(api, info) || !info.resource) {
		logger::error("[ORG] WrapBuffer: '{}' has no Vulkan buffer", a_buffer.GetName());
		return result;
	}
	const auto buffer = rhi::vulkan::from_native_void<VkBuffer>(info.resource);
	if (FAILED(impl->createBufferFromVkBuffer(globals::d3d::device, &a_desc, buffer, result.put()))) {
		logger::error("[ORG] WrapBuffer: DXVK rejected '{}'", a_buffer.GetName());
		result = nullptr;
	} else {
		// The D3D11 view of the graph's buffer: named after it, so VRAM attribution lists the two together.
		Util::SetResourceName(result.get(), "%s (D3D11)", a_buffer.GetName().c_str());
	}
	return result;
}

winrt::com_ptr<ID3D11Resource> RenderGraphRuntime::WrapTexture(const rhi::Resource& a_image, const DxvkOrgInteropTextureWrap& a_wrap,
	DxvkOrgInteropResourceInfo& a_info, const char* a_name, const D3D11_SUBRESOURCE_DATA* a_initialData, RenderGraph::Engine::Native::WrapFlags a_flags)
{
	winrt::com_ptr<ID3D11Resource> result;
	// Native mode: a native texture handle over the port's image. DXVK's wrap only queues its zero fill, so guest ignores a_flags.
	if (IsActive() && impl->native)
		return RenderGraph::Engine::Native::WrapTexture(a_image, a_wrap, a_info, a_name, a_initialData, a_flags);
	if (!IsActive())
		return result;
	rhi::VulkanResourceInfo info{};
	if (!rhi::vulkan::get_resource_info(a_image, info) || !info.resource) {
		logger::error("[ORG] WrapTexture: '{}' has no Vulkan image", a_name);
		return result;
	}
	auto wrap = a_wrap;
	wrap.version = DXVK_ORG_INTEROP_VERSION;
	wrap.image = rhi::vulkan::from_native_void<VkImage>(info.resource);
	wrap.imageFormat = static_cast<VkFormat>(info.nativeFormat);
	wrap.imageFlags = info.flags;
	wrap.imageUsage = info.usage;
	a_info = {};
	a_info.version = DXVK_ORG_INTEROP_VERSION;
	const HRESULT created = a_initialData ? impl->createTextureFromVkImageWithData(globals::d3d::device, &wrap, a_initialData, result.put(), &a_info) :
	                                        impl->createTextureFromVkImage(globals::d3d::device, &wrap, result.put(), &a_info);
	if (FAILED(created)) {
		logger::error("[ORG] WrapTexture: DXVK rejected '{}' (format {}, usage 0x{:X}, flags 0x{:X}; see DXVK's log)", a_name,
			wrap.format, wrap.imageUsage, wrap.imageFlags);
		result = nullptr;
	} else {
		// The D3D11 view of the graph's image, named after it as WrapBuffer names buffers.
		Util::SetResourceName(result.get(), "%s (D3D11)", a_name);
	}
	return result;
}
