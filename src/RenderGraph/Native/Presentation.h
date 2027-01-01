#pragma once

#include "RenderGraph/Frame/PresentationConfig.h"

#include <ORGModuleServices/Presenter.h>

#include <d3d11.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace org
{
	class Resource;
	class VersionedTexture;
}

namespace RenderGraph::Engine::Native
{
	/**
	 * @brief The native swap chain: kFRAMEBUFFER's slot, which every present copies, the queued and paced presents, and the swap chain made
	 * for each PresentationConfig.
	 *
	 * The render owner asks, and the submission thread makes the presents and the swap chains in the order they were asked for. What
	 * either tells the other is an atomic or travels with the queued work.
	 *
	 * A frame revision that changes PresentationConfig asks for a swap chain and is adopted once that is made, so a frame presents into a
	 * swap chain made for the revision it runs. A change without frame generation before and after is asked for at the adoption instead,
	 * after the presents queued so far, so the old swap chain presents every frame of the old revision.
	 */
	class Presentation final
	{
	public:
		/** @brief Never destroyed: the submission thread may present until the process ends. */
		static Presentation& Get();

		/** @name The device's part */
		/** @{ */
		/** @brief With the device: makes the first swap chain, for the engine's window, and kFRAMEBUFFER's first version. Fatal on failure. */
		void Create(const DXGI_SWAP_CHAIN_DESC& a_desc);
		/** @brief When the window closes, with the render thread parked: finishes the presents and shows nothing more. */
		void Shutdown();
		/** @brief For a stall report on D3D12: queued and done presents, the swap chain's statistics and the window's state. Any thread; racy. */
		std::string Describe();
		/** @brief Null before Create. Any thread. */
		HWND Window() const { return window; }
		/** @} */

		/** @name kFRAMEBUFFER. Render owner */
		/** @{ */
		/** @brief Its slot. The versions are made here until the engine target set adopts it. */
		const std::shared_ptr<org::VersionedTexture>& BackBufferSlot() const { return backBufferSlot; }
		/**
		 * @brief The engine target set adopted BackBufferSlot (another slot is fatal). From then on GetBuffer answers a_field, and a resize
		 * makes no version. Once, at Engine::Setup, before the first frame that draws into it.
		 */
		void AdoptBackBufferSlot(const std::shared_ptr<org::VersionedTexture>& a_slot, winrt::com_ptr<ID3D11Texture2D> a_field);
		/** @brief The format of kFRAMEBUFFER and the swap chain's images, without sRGB. Any thread. */
		DXGI_FORMAT Format() const { return format; }
		/** @} */

		/** @name The engine's swap chain */
		/** @{ */
		HRESULT GetBuffer(UINT a_buffer, REFIID a_riid, void** a_out) const;
		/**
		 * @brief Render owner. 0 and UNKNOWN keep the count and the format. The submission thread resizes the swap chain after the presents
		 * queued so far; a newer request supersedes it. Until kFRAMEBUFFER has a version of the new size, presents copy the smaller extent.
		 */
		void ResizeBuffers(uint32_t a_count, uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format);
		void FillDesc(DXGI_SWAP_CHAIN_DESC& a_out) const;
		/** @brief Frames ended, shown or not. Any thread. */
		uint64_t Presents() const { return queuedPresents.load(std::memory_order_relaxed); }
		/** @brief Any thread. The swap chain takes it at the next present. */
		void SetFrameLatency(uint32_t a_frames);
		uint32_t FrameLatency() const { return frameLatency.load(std::memory_order_relaxed); }
		/** @} */

		/** @name Presents. Render owner */
		/** @{ */
		/** @brief The engine's Present. The submission thread makes it, after the frame's epochs. */
		HRESULT Present(UINT a_syncInterval, UINT a_flags);
		/** @brief Ends the frame as a present does, waits included, and leaves the last picture on the screen. */
		void Hold();
		/**
		 * @brief Waits until the previous present has finished and the GPU has finished the one frameLatency + 1 back. The render thread also
		 * calls it before it takes Renderer::Lock for the frame's end, which the present would hold meanwhile. a_freeSlice: run queued driver
		 * frees in the waits (FreeSlice.h).
		 */
		void Pace(bool a_freeSlice = false);
		/** @} */

		/** @name What the swap chain is made for */
		/** @{ */
		/**
		 * @brief Render owner. The frame generation method wanted, and the vsync its presentation layer is made with (none without a method).
		 * The colour space stays the one HDR Display wrote. A change is a frame revision of its own.
		 */
		void Want(FrameGen::Method a_method, bool a_vsync);
		/** @brief Render owner. Whether the swap chain should take HDR10. */
		void WantHdr(bool a_hdr);
		/** @brief The method whose swap chain the frame presents into. None while a new swap chain is on its way. Any thread. */
		FrameGen::Method FrameMethod() const { return frameMethod.load(std::memory_order_acquire); }
		/** @brief The game resized, and the swap chain has not followed yet. Any thread. */
		bool Resizing() const { return resizesDone.load(std::memory_order_acquire) != resizesAsked.load(std::memory_order_acquire); }
		/**
		 * @brief Whether the window's surface takes HDR10 (ST.2084, Rec. 2020), read when the swap chain is made and when the display changes.
		 * On Wine it is what the host's Vulkan surface offers. Nothing before there is a swap chain. Any thread.
		 */
		std::optional<bool> OutputTakesHdr10() const;
		/** @brief The window's thread: the window is on another monitor, or a display's mode changed. OutputTakesHdr10 follows with a present. */
		void NoteOutputChanged();
		/** @brief For a diagnostic capture: the config wanted and the frame's, and the swap chains asked for and made. Render owner. */
		std::string DescribeConfig() const;
		/** @} */

	private:
		using Outcome = org::services::Presenter::Outcome;

		Presentation() = default;

		struct PresentSource
		{
			std::shared_ptr<org::Resource> graph;
			uint32_t width = 0, height = 0;
			bool hdr10 = false;  // the frame composed it for HDR10, so only an HDR10 swap chain may show it
		};
		struct Replacement
		{
			FrameGen::PresentationConfig config;
			uint64_t serial = 0;
		};
		/** @brief Read and reset by LogStats. */
		struct StepStats
		{
			uint64_t count = 0;
			double totalMs = 0.0, maxMs = 0.0;
			void Add(std::chrono::steady_clock::duration a_duration);
			std::string Take();
		};

		/** @brief The device is lost or the window closed, so nothing more is shown. */
		bool Lost() const { return !presenter || presenter->Lost(); }

		// Render owner.

		/** @brief kFRAMEBUFFER's next version until the engine target set adopts the slot. The first call makes the slot. Fatal on failure. */
		void MakeBackBuffer();
		/** @brief The slot's current version. Empty when it has no readable description. */
		PresentSource CurrentSource() const;
		/** @brief Queues a_work on the submission thread as the outstanding present, after Pace. It gets the time at which it started. */
		void QueuePresent(std::function<void(std::chrono::steady_clock::time_point)> a_work);
		/** @brief Writes the config wanted, as a request of its own. */
		void Write(FrameGen::PresentationConfig a_config, std::string_view a_why);
		/** @brief Has the submission thread make a swap chain for a_config after the presents queued so far. The latest request wins. */
		void Request(const FrameGen::PresentationConfig& a_config);

		// Submission thread, under presentLock.

		void MakePresenter(rhi::SwapchainPtr a_swapchain, uint32_t a_bufferCount);
		/** @brief One more than frameLatency, so that the swap chain's own wait never blocks: Pace paces first. */
		bool SetSwapchainLatency();
		/**
		 * @brief How many images a swap chain gets. Without v-sync and a presentation layer Vulkan's has at least four: with three, the display
		 * can hold two while the third is still being copied into, and the next present then waits for a refresh. Its presents queue
		 * nothing, so another image adds no latency. With v-sync every image is a frame that waits.
		 */
		uint32_t ImagesFor(bool a_vsync, bool a_layer) const;
		/** @brief Makes the images again when v-sync changed their number. */
		void KeepImageCount();
		void Replace(const FrameGen::PresentationConfig& a_config, uint64_t a_serial);
		/**
		 * @brief Copies a_source into the swap chain image and presents. A swap chain that has to be remade takes the window's client size,
		 * which can be ahead of the engine's own resize.
		 */
		void Show(bool a_vsync, const PresentSource& a_source);
		/** @brief After a call of the presenter. */
		void NoteOutcome(Outcome a_outcome);
		/** @brief The present's own waits are over (presentWaits). */
		void LeaveWaits();
		/** @brief Logs what paces presents, when it changed. */
		void LogPacing();
		/** @brief Every ten seconds. No CPU time readout shows a present that blocks. */
		void LogStats();

		// Held by the submission thread's work here, only so that Describe can tell whether some is running.
		std::mutex presentLock;
		std::unique_ptr<org::services::Presenter> presenter;
		HWND window = nullptr;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		// The format the game asked for when the surface had none like it, since later ResizeBuffers calls name it again.
		DXGI_FORMAT substitutedFormat = DXGI_FORMAT_UNKNOWN;
		// The engine's last ResizeBuffers. The swap chain can have more images (ImagesFor).
		std::atomic<uint32_t> bufferCount = 2;
		std::atomic<uint32_t> frameLatency = 2;
		// The latest resize asked for. An older one still queued does nothing.
		std::atomic<uint64_t> resizesAsked = 0, resizesDone = 0;
		// At most one present is outstanding.
		std::atomic<uint64_t> queuedPresents = 0, donePresents = 0;
		// The outstanding present is in its own waits. The render thread frees queued driver memory only meanwhile
		// (FreeSlice::Window::PresentWait).
		std::atomic<bool> presentWaits = false;
		// When the last present left its waits, in steady_clock nanoseconds.
		std::atomic<int64_t> leftWaitsNs = 0;
		// Shutdown ran, so showing nothing more is intended.
		std::atomic<bool> windowCloses = false;
		// The swap chains asked for, and the request the current one was made for. 0 is the first swap chain.
		std::atomic<uint64_t> requested = 0, made = 0;
		std::atomic<bool> takesHdr10 = false;
		// A presentation layer's surface is lost. The render owner asks for the new one, since the layer's plugin goes off first.
		std::atomic<bool> layerSurfaceLost = false;
		std::atomic<FrameGen::Method> frameMethod = FrameGen::Method::kNone;

		// Render owner.
		uint32_t width = 0, height = 0;
		std::shared_ptr<org::VersionedTexture> backBufferSlot;
		// What GetBuffer answers: the startup version, later the target set's field.
		winrt::com_ptr<ID3D11Texture2D> backBuffer;
		bool setAdopted = false;  // the set has adopted the slot
		bool frameHdr10 = false;  // the adopted revision composes its frames for HDR10
		// The config last asked for, which is request `requested`.
		FrameGen::PresentationConfig asked{};

		// Submission thread.
		bool vsync = false;             // the last present's
		uint32_t swapchainLatency = 0;  // the frameLatency the swap chain was given
		Replacement madeFor{};
		// A replacement the window could not take yet, made by the first present with a client area.
		std::optional<Replacement> waitingReplacement;
		// What the present in progress measured, for PresentTrace. presentedNs is 0 when nothing was shown.
		struct
		{
			int64_t presentedNs = 0;
			double acquireMs = 0.0, callMs = 0.0;
		} lastPresent;
		// The swap chain's Present call, the whole queued present, and its wait in the thread's queue.
		StepStats callStats, taskStats, lagStats;
	};
}
