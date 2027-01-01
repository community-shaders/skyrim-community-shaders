#pragma once

// The D3D11 device for other plugins, one implementation per native backend. It makes the device, the textures of the overlays' rings (the side device
// writes, native reads) and the engine mirrors (native writes, the side device reads).

#include <d3d10.h>
#include <d3d11_4.h>
#include <rhi.h>
#include <winrt/base.h>

#include <atomic>
#include <cstdint>
#include <memory>

namespace RenderGraph::Engine::Tripwire::ForeignDraws::SideDevice
{
	/** @brief The VRAM owner of the textures CS makes on the side device: overlay rings and targets, and engine mirrors. */
	inline constexpr const char* kOwnTextures = "CS/Overlays of other plugins";

	/** @brief A texture both devices use, which rests in one state between their uses. */
	struct RingTexture
	{
		virtual ~RingTexture() = default;

		winrt::com_ptr<ID3D11Texture2D> texture;
		rhi::ResourcePtr image;
		// Common (Vulkan's GENERAL, D3D12's common state) or CopyDest.
		rhi::ResourceLayout rest = rhi::ResourceLayout::Common;
		// Whether its initial clear is on the queue. Native writes it only after that.
		std::atomic<bool> made{ true };
	};

	/** @brief Made on the first foreign call; lives to the process's end. */
	class Backend
	{
	public:
		virtual ~Backend() = default;

		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> immediate;  // ID3D10Multithread protected

		/** @brief Null on failure (logged). */
		virtual std::shared_ptr<RingTexture> MakeRingTexture(const char* a_name, UINT a_width, UINT a_height) = 0;

		/**
		 * @brief An engine mirror for a_source, the engine texture's native image, with a_desc's kind of binding. The formats must match exactly.
		 * a_sizeOfDesc takes the size from a_desc, for an image that is one texel until its memory is wanted. Holds zeros at first. Null on
		 * failure (logged).
		 */
		virtual std::shared_ptr<RingTexture> MakeMirror(const char* a_name, const D3D11_TEXTURE2D_DESC& a_desc, rhi::Resource a_source, bool a_sizeOfDesc) = 0;

		/** @brief Around the side device's use on its immediate context. The caller submits after EndUse. */
		virtual void BeginUse(RingTexture&) {}
		virtual void EndUse(RingTexture&) {}

		/** @brief Hands the GPU what the immediate context recorded. */
		virtual void Submit() { immediate->Flush(); }

		/** @brief Once, before Signal and Finished. False when the device has no fences. */
		bool MakeFence()
		{
			winrt::com_ptr<ID3D11Device5> maker;
			return SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(maker.put()))) && SUCCEEDED(immediate->QueryInterface(IID_PPV_ARGS(signaller.put()))) &&
			       SUCCEEDED(maker->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
		}

		/**
		 * @brief Under a ContextLock: a number that Finished reaches once the GPU did what the immediate context recorded so far. The caller submits.
		 * It is a fence because an event query never reads done on D3D11On12 while lists keep running.
		 */
		std::uint64_t Signal()
		{
			signaller->Signal(fence.get(), ++signalled);
			return signalled;
		}

		/** @brief Any thread. */
		std::uint64_t Finished() const { return fence->GetCompletedValue(); }

		/** @brief Until Finished reaches a_signalled, which was submitted. A plugin's thread, without a ContextLock. */
		void Wait(std::uint64_t a_signalled) const
		{
			const winrt::handle reached{ CreateEventW(nullptr, FALSE, FALSE, nullptr) };
			if (reached && SUCCEEDED(fence->SetEventOnCompletion(a_signalled, reached.get())))
				WaitForSingleObject(reached.get(), INFINITE);
		}

	private:
		winrt::com_ptr<ID3D11DeviceContext4> signaller;
		winrt::com_ptr<ID3D11Fence> fence;
		std::uint64_t signalled = 0;
	};

	/**
	 * @brief The side immediate context's own lock (ID3D10Multithread). A plugin may hold it around calls that take CS's locks. So under a lock of
	 * CS's, take this one first to use the immediate context, or the device where that may use it.
	 */
	class ContextLock
	{
	public:
		explicit ContextLock(Backend& a_side)
		{
			if (SUCCEEDED(a_side.immediate->QueryInterface(IID_PPV_ARGS(multithread.put()))))
				multithread->Enter();
		}
		~ContextLock()
		{
			if (multithread)
				multithread->Leave();
		}
		ContextLock(const ContextLock&) = delete;
		ContextLock& operator=(const ContextLock&) = delete;

	private:
		winrt::com_ptr<ID3D10Multithread> multithread;
	};

	/** @brief DXVK on the native Vulkan device. Null when it cannot be made (logged). */
	std::unique_ptr<Backend> MakeVulkan();

	/** @brief D3D11On12 on the native D3D12 device. Null when it cannot be made (logged). */
	std::unique_ptr<Backend> MakeD3D12();
}
