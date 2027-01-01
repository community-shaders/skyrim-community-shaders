#pragma once

#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <winrt/base.h>

struct DxvkOrgImportDeviceInfo;
struct NativeVulkanDeviceInfo;
struct NativeResourceInfo;
struct VkQueue_T;
struct NativeTextureWrap;

namespace rhi
{
	class CommandList;
	class DevicePtr;
	class Resource;
	struct QueueProgress;
}

namespace org
{
	class ExternalTextureResource;
	class PixelBuffer;
	class Range;
	class RangeItem;
	class Runtime;
}

/** @brief The native renderer. CS makes a BasicRHI device, and the engine's device, context and swap chain are tripwire handles over it. */
namespace RenderGraph::Engine::Native
{
	/** @brief Whether the device exists (stage 3). Any thread. */
	bool Active();

	/** @brief Logs one startup stage line, so that a failed start shows how far it got. */
	void Stage(std::string_view a_stage, std::string_view a_detail = {});

	/** @brief Logs what failed, then ends the process with a message box. */
	[[noreturn]] void Fail(std::string_view a_dependency, std::string_view a_why);

	/** @brief Stage 1. Fails on a switch that turns off what rendering needs. Must run before any other switch is read. */
	void ApplySwitches();

	/** @brief Ends the process with a message box: without Drawcall Limit Fix nothing would draw the world. */
	[[noreturn]] void RequireDclf(std::string_view a_cause);

	/** @brief Stage 2. Fails when another mod loaded DXVK. Needs the features' boot state. */
	void CheckStartup();

	/** @brief Stage 3, in place of D3D11CreateDeviceAndSwapChain. */
	HRESULT CreateDeviceAndSwapChain(IDXGIAdapter* a_adapter, DXGI_SWAP_CHAIN_DESC* a_desc, IDXGISwapChain** a_swapChain, ID3D11Device** a_device,
		D3D_FEATURE_LEVEL* a_featureLevel, ID3D11DeviceContext** a_context);

	/** @brief Logs who called CS's device creation hook. A plugin there can replace the objects the hook returns. */
	void NoteDeviceCreationCaller(const void* a_caller);

	/** @brief Logs the engine's fields before its own InitD3D, who called CS's hook and where the hook's call leads. */
	void BeforeInitD3D(const void* a_caller, const void* a_target);

	/** @brief Checks that the engine's fields hold the native handles. */
	void AfterInitD3D();

	/** @brief Logs any engine field that a plugin replaced after startup. */
	void ReportEngineFields(std::string_view a_when);

	/** @brief Null before stage 3. */
	std::shared_ptr<rhi::DevicePtr> Device();

	/** @brief ORG's runtime, made with the device. RenderGraphRuntime::Initialize takes it once; null after that. */
	std::shared_ptr<org::Runtime> TakeGraphRuntime();

	/** @brief The Vulkan or D3D12 resource behind a buffer, texture or view the native device made. */
	bool DescribeResource(const IUnknown* a_object, NativeResourceInfo& a_info);

	/** @brief Whether the first contents of a native texture or buffer are in, so any queue may read it. Any thread. */
	bool ContentsReady(const IUnknown* a_object);

	/** @brief For a report: why DescribeResource refused a_object. Any thread. */
	std::string WhyNotDescribed(const IUnknown* a_object);

	/**
	 * @name Graph-owned textures. A shader-only texture made with contents is "exempt": it rests untracked in the shader-read state
	 * until a context write promotes it. Every other one is tracked as a persistent ORG texture once the graph is up.
	 */
	/** @{ */
	/** @brief Points the record of each texture that ORG moved at its new image. Render thread, at the frame's end after the host's commit. */
	void FollowRelocations();

	/** @brief An exempt texture as a read-only graph resource whose view has a_srvFormat (UNKNOWN: any). Null for other textures. Any thread. */
	std::shared_ptr<org::ExternalTextureResource> ImmutableTextureOf(const IUnknown* a_texture, DXGI_FORMAT a_srvFormat);

	/** @brief The graph resource of an exempt texture that the context wrote later. Null for any other, and until its first contents are in. Any thread. */
	std::shared_ptr<org::ExternalTextureResource> PromotedTextureOf(const IUnknown* a_object);

	/** @brief False for exempt textures, promoted or not. Any thread. */
	bool IsTrackedTexture(const IUnknown* a_object);
	/** @} */

	struct ResourceFacts
	{
		std::uint64_t serial = 0;     // unique for the session
		std::uint32_t bindFlags = 0;  // D3D11_BIND_*
		std::uint32_t usage = 0;      // D3D11_USAGE
		std::uint32_t dimension = 0;  // D3D11_RESOURCE_DIMENSION
		bool initialData = false;
		bool written = false;   // by the immediate context
		bool streamed = false;  // a streaming shell's window
		// 0 host-made, 1 tracked ORG texture, 2 exempt.
		std::uint8_t ownership = 0;
		bool promoted = false;
		bool graphOwned = false;
		std::uint32_t storedFormat = 0;  // the image's backend format (a VkFormat on Vulkan), 0 for a buffer
		std::uint32_t viewFormat = 0;
		std::uint32_t components = 0;  // its views' swizzle, a VkComponentSwizzle byte per channel, 0 for identity
	};

	/** @brief False when native did not make a_object. Any thread. */
	bool DescribeFacts(const void* a_object, ResourceFacts& a_out);

	/** @name The device, for profilers, vendor SDKs and other plugins' side device. */
	/** @{ */
	/** @brief False on D3D12. */
	bool DescribeVulkanDevice(NativeVulkanDeviceInfo& a_info);

	/** @brief For dxvkCreateDeviceOnVkDevice. The two vectors hold the names a_info points at. False on D3D12 or before the device exists. */
	bool DescribeDeviceForDxvk(DxvkOrgImportDeviceInfo& a_info, std::vector<const char*>& a_instanceExtensions, std::vector<const char*>& a_deviceExtensions);

	/** @brief For D3D11On12: ID3D12Device and ID3D12CommandQueue, not retained. False on Vulkan or before the device exists. */
	bool DescribeDeviceForD3D11On12(IUnknown*& a_device, IUnknown*& a_queue);

	/** @brief 0 without an adapter. */
	std::uint64_t AdapterLuid();

	/** @brief Whether the device has too few graphics queues for a Streamline feature (an sl::Feature), which must stay unused then. */
	bool StreamlineLacksQueues(std::uint32_t a_feature);

	/** @brief Null before the native device exists. */
	HWND Window();

	/** @brief What vendor SDK commands need for one image. On Vulkan, view is destroyed after the commands. */
	struct ExternalImageInfo
	{
		void* native = nullptr;
		std::uint64_t view = 0;
		std::uint64_t state = 0;
		std::uint32_t format = 0;
		std::uint32_t width = 0, height = 0, mips = 1, layers = 1;
		std::uint32_t usage = 0;  // VkImageUsageFlags on Vulkan
	};

	/**
	 * @brief For vendor SDK commands in a pass's Record, with images in the common state. The pass keeps a_views until the GPU is past them.
	 * a_work names the commands in diagnostic captures.
	 */
	bool DescribeForCommands(rhi::CommandList& a_list, const std::string& a_work, std::span<const rhi::Resource> a_images, void*& a_nativeList, std::vector<ExternalImageInfo>& a_infos,
		std::shared_ptr<const void>& a_views, std::string& a_why);

	/** @brief Runs a_callback now, under the queue lock. */
	HRESULT __stdcall RunOnGraphicsQueue(ID3D11Device* a_device, void (*a_callback)(void*, VkQueue_T*), void* a_user);
	/** @} */

	/** @brief How WrapTexture treats the image. */
	enum class WrapFlags : std::uint32_t
	{
		None = 0,
		/** @brief CPU only, so any thread. The image stays Undefined, and its graph resource must give it its first contents. */
		DeferInitialize = 1,
		/** @brief As None, without the wait: a graph gets the image only once ContentsReady says so. */
		ReadyLater = 2,
	};

	/** @brief A handle over a port's BasicRHI image. Unless a_flags say otherwise, moves it into Common, zeroes it or uploads a_data, and waits. */
	winrt::com_ptr<ID3D11Resource> WrapTexture(const rhi::Resource& a_image, const NativeTextureWrap& a_wrap, NativeResourceInfo& a_info,
		const char* a_name, const D3D11_SUBRESOURCE_DATA* a_data, WrapFlags a_flags = WrapFlags::None);

	/** @brief Whether WrapGraphTexture supports the format, which can't need a swizzle. Any thread. */
	bool CanWrapGraphTexture(DXGI_FORMAT a_format, UINT a_bindFlags, std::string& a_why);

	/**
	 * @brief A handle over an ORG texture. The record and every view over the handle follow ORG's moves (FollowRelocations). Without
	 * DeferInitialize it gives the texture its first layout and zeroes it, and the caller then registers it in ImageRegistry in place of
	 * the entry made here. Null on failure.
	 */
	winrt::com_ptr<ID3D11Resource> WrapGraphTexture(const std::shared_ptr<org::PixelBuffer>& a_texture, const NativeTextureWrap& a_wrap,
		NativeResourceInfo& a_info, const char* a_name, WrapFlags a_flags = WrapFlags::None);

	/** @brief Updates a WrapGraphTexture handle after a move. Returns the image as ImageRegistry keys it, or 0 for other handles. Render thread. */
	std::uint64_t FollowGraphTexture(const IUnknown* a_texture);

	/**
	 * @brief A handle that holds an object in the geometry pool. It keeps the range that DescribeResource first answers with, since
	 * whoever asked may keep the address. Null on failure. Any thread.
	 */
	winrt::com_ptr<ID3D11Buffer> WrapGeometry(std::shared_ptr<org::RangeItem> a_item, const D3D11_BUFFER_DESC& a_desc, const char* a_name);

	/** @brief An image with an allocation of its own, for the memory reports. */
	struct OwnImage
	{
		std::string name;
		std::string detail;  // extent, mips, layers and format
		std::uint64_t bytes = 0;
	};

	/** @brief The live images native made that way, which no tracked resource counts. Any thread. */
	std::vector<OwnImage> OwnImages();

	/** @name Texture streaming shells: textures without storage, read through the window that the streamer sets. */
	/** @{ */
	bool CreateStreamShell(const D3D11_TEXTURE2D_DESC& a_desc, ID3D11Texture2D** a_texture, ID3D11ShaderResourceView** a_view);
	/** @brief a_gone runs with a_user when the shell view's last reference goes. Fails on a view that is no shell or already enabled. */
	HRESULT StreamEnableView(ID3D11ShaderResourceView* a_shell, void (*a_gone)(std::uint64_t), std::uint64_t a_user);
	void StreamSetWindow(ID3D11ShaderResourceView* a_shell, ID3D11ShaderResourceView* a_window);
	/** @} */

	/** @brief At window close: waits for the last present and destroys the swap chain and back buffer. */
	void Shutdown();
}
