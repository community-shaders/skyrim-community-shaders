#pragma once

// Native mode's D3D11 device for other plugins (ForeignDraws), one implementation per native backend:
// - Vulkan: DXVK on the native VkDevice and graphics queue (SideDeviceVulkan.cpp).
// - D3D12: D3D11On12 on the native ID3D12Device and graphics queue (SideDeviceD3D12.cpp).
// Each makes the device and the overlay ring's textures, which the side device writes and native reads. ForeignDraws does the
// rest the same way for both: routing plugins' calls, the lists, the ring and its display.

#include <d3d11.h>
#include <rhi.h>
#include <winrt/base.h>

#include <memory>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
	/**
	 * @brief One overlay ring texture: the side device's interface to it and native's import of it. Native reads it while the side
	 * device writes another, with no layout or state change on either side.
	 */
	struct RingTexture
	{
		virtual ~RingTexture() = default;

		winrt::com_ptr<ID3D11Texture2D> texture;
		rhi::ResourcePtr image;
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

		/** @brief Brackets the side device's use of a ring texture on its immediate context; the caller flushes after EndUse. */
		virtual void BeginUse(RingTexture&) {}
		virtual void EndUse(RingTexture&) {}
	};

	/** @brief DXVK on the native Vulkan device. Null when it cannot be made (logged). */
	std::unique_ptr<Backend> MakeVulkan();

	/** @brief D3D11On12 on the native D3D12 device. Null when it cannot be made (logged). */
	std::unique_ptr<Backend> MakeD3D12();
}
