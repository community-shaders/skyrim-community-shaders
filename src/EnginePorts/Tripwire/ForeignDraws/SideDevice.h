#pragma once

// Native mode's D3D11 device for other plugins (ForeignDraws), one implementation per native backend:
// - Vulkan: DXVK on the native VkDevice and graphics queue (SideDeviceVulkan.cpp).
// - D3D12: D3D11On12 on the native ID3D12Device and graphics queue (SideDeviceD3D12.cpp).
// Each makes the device, the overlay ring's textures (the side device writes them, native reads them) and the engine mirrors
// (native copies an engine texture into one, the side device reads it). ForeignDraws does the rest the same way for both: routing
// plugins' calls, the lists, the ring and its display, the mirrors' copies (EngineMirrors.h).

#include <d3d11.h>
#include <rhi.h>
#include <winrt/base.h>

#include <atomic>
#include <memory>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
	/**
	 * @brief A texture both devices use: the side device's interface to it and native's import of it. It rests in one state between
	 * the two devices' uses (rest): a ring texture native reads while the side device writes another, or an engine mirror native
	 * copies into before the side device's lists read it.
	 */
	struct RingTexture
	{
		virtual ~RingTexture() = default;

		winrt::com_ptr<ID3D11Texture2D> texture;
		rhi::ResourcePtr image;
		// The layout native finds it in and leaves it in: Common (Vulkan's GENERAL, D3D12's common state) or CopyDest.
		rhi::ResourceLayout rest = rhi::ResourceLayout::Common;
		// Whether what the side device does to the texture when it makes it is on the queue. Native writes it only after that.
		std::atomic<bool> made{ true };
	};

	/** @brief A native backend's side device. Made once, on the first foreign call; lives to the process's end. */
	class Backend
	{
	public:
		virtual ~Backend() = default;

		/** @brief Where plugins create, and where their lists run (ID3D10Multithread protected). */
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> immediate;

		/** @brief A ring texture at a size, imported into native, with its resources named after a_name. Null on failure (logged). */
		virtual std::shared_ptr<RingTexture> MakeRingTexture(const char* a_name, UINT a_width, UINT a_height) = 0;

		/**
		 * @brief An engine mirror: a texture for a_desc (the engine's own description; its bind flags are the side device's), at the
		 * size and format of a_source, the native image native copies the engine texture from. The format must match a_source's
		 * exactly, as the copy reinterprets nothing. a_sizeOfDesc takes the size from a_desc instead, for an engine texture whose
		 * image is one texel until its memory is wanted. A new mirror holds zeros. Null when it cannot be made (logged).
		 */
		virtual std::shared_ptr<RingTexture> MakeMirror(const char* a_name, const D3D11_TEXTURE2D_DESC& a_desc, rhi::Resource a_source, bool a_sizeOfDesc) = 0;

		/** @brief Brackets the side device's use of a shared texture on its immediate context; the caller flushes after EndUse. */
		virtual void BeginUse(RingTexture&) {}
		virtual void EndUse(RingTexture&) {}
	};

	/** @brief DXVK on the native Vulkan device. Null when it cannot be made (logged). */
	std::unique_ptr<Backend> MakeVulkan();

	/** @brief D3D11On12 on the native D3D12 device. Null when it cannot be made (logged). */
	std::unique_ptr<Backend> MakeD3D12();
}
