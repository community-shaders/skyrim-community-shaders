// FrameGen::NativePresenter over the native device: the presentation it adopts, frame generation's requests to replace
// the swap chain, and present pacing while frame generation holds presents.

#include "RenderGraph/Native/NativeDeviceInternal.h"

namespace FrameGen
{
	namespace
	{
		namespace NativeDevice = RenderGraph::Engine::Native;

		/** @brief What the swap chain is now. Any thread. */
		NativeDevice::PresentationState AdoptedPresentation(NativeDevice::NativeState& a_device)
		{
			std::lock_guard guard(a_device.presentationLock);
			return a_device.adoptedPresentation;
		}
	}

	NativePresenter& NativePresenter::Get()
	{
		static NativePresenter presenter;
		return presenter;
	}

	bool NativePresenter::Available() const
	{
		if (!NativeDevice::Active())
			return false;
		const auto* streamline = Streamline::GetSingleton();
		return streamline->IsFSRFGSupported() || streamline->IsDLSSGSupported();
	}

	SurfaceState NativePresenter::Surface() const
	{
		const auto* device = NativeDevice::g_device;
		if (!device)
			return {};
		const auto& state = device->framePresentation;
		SurfaceState surface;
		surface.format = static_cast<rhi::Format>(state.format);
		surface.hdr10 = state.hdr10;
		surface.serial = state.serial;
		// Ready while no replacement is in flight, so the frame's inputs match what it presents into. A revision asks for one at
		// a frame's Begin and is adopted with its result.
		surface.ready = state.serial == RequestedSerial();
		return surface;
	}

	void NativePresenter::Adopt(const PresentationConfig& a_config, const PresentationChange& a_change)
	{
		auto* device = NativeDevice::g_device;
		if (!device)
			return;
		// Frames see a new presentation only with the revision made for it.
		if (!a_change.atAdoption) {
			if (::FrameAnchors::IsRenderOwner())
				device->framePresentation = AdoptedPresentation(*device);
			return;
		}
		// A change without a presentation layer asked for inside the adoption point: the submission thread replaces the swap chain after the presents
		// queued so far, so earlier frames present into the old swap chain and the frames of the adopted revision into the new one.
		RequestConfig(a_config, "at the frame revision's adoption");
		if (!::FrameAnchors::IsRenderOwner())
			return;
		auto state = AdoptedPresentation(*device);
		// ReplacePresentation presents SDR when the output does not take HDR10.
		const bool hdr10 = a_config.hdr && device->hdr10Supported.load(std::memory_order_relaxed);
		state.serial = RequestedSerial();
		state.hdr10 = hdr10;
		state.format = static_cast<std::uint32_t>(hdr10 ? rhi::Format::R10G10B10A2_UNorm : device->swapchainFormat);
		device->framePresentation = state;
	}

	void NativePresenter::RequestConfig(const PresentationConfig& a_config, const char* a_reason)
	{
		logger::info("[FrameGen] native presentation requested ({})", a_reason ? a_reason : "no reason given");
		if (!NativeDevice::g_device)
			return;
		NativeDevice::RunPresentationLeaving();
		const uint64_t serial = NextRequest();
		logger::info("[ORG native] presentation request {}: {}; the submission thread replaces the swap chain", serial, std::format("{}", a_config));
		// After the presents queued so far. The latest request wins, so a superseded one does nothing.
		RenderGraphRuntime::Get().QueueOnSubmitThread([a_config, serial] {
			auto* device = NativeDevice::g_device;
			if (!device || Get().RequestedSerial() != serial)
				return;
			std::lock_guard guard(device->presentLock);
			device->ReplacePresentation(a_config, serial);
		});
	}

	uint64_t NativePresenter::Replace(const PresentationConfig& a_config, const char* a_reason)
	{
		RequestConfig(a_config, a_reason);
		return NativeDevice::g_device ? RequestedSerial() : 0;
	}

	void NativePresenter::SetTornDown(TornDownStep a_tornDown)
	{
		// Also for replacements other callers ask for (HDR's colour space), so a pending unload goes through them. A load waits for its own request.
		StoreTornDown(std::move(a_tornDown));
		auto* device = NativeDevice::g_device;
		if (!device)
			return;
		// DLSS-G's mode goes off before every swap chain change, whoever asks for it: every request and the engine's ResizeBuffers.
		std::lock_guard guard(device->presentationLock);
		device->leaving = [] { Streamline::GetSingleton()->TurnDLSSGOffBeforeSwapchainChange(); };
	}

	bool NativePresenter::LayerPaces() const
	{
		const auto* device = NativeDevice::g_device;
		return device && device->framePresentation.presentationLayer;
	}

	void NativePresenter::HoldPresent()
	{
		globals::d3d::context->Flush();
		auto* device = NativeDevice::g_device;
		if (!device || !device->graphics)
			return;
		// The CPU cannot run ahead and free per-frame resources, such as the upscaler's views, while the GPU still reads them.
		static std::deque<rhi::QueueProgress> frames;
		const auto progress = device->graphics.Progress();
		if (!progress.timeline || !progress.submitted)
			return;
		frames.push_back(progress);
		while (frames.size() > device->frameLatency) {
			auto oldest = frames.front();
			frames.pop_front();
			ZoneScopedN("CS.Native.HeldPresentPace");
			(void)oldest.timeline.HostWait(oldest.submitted, 250);
		}
	}

	void NativePresenter::SetColorSpace(bool a_hdr)
	{
		const auto* device = NativeDevice::g_device;
		if (!device)
			return;
		const auto& presentation = device->framePresentation;
		if (a_hdr == presentation.hdr10)
			logger::info("[HDR] swap chain color space is {} (native, request {})", a_hdr ? "HDR10 (PQ/BT.2020)" : "SDR (sRGB)", presentation.serial);
		else
			logger::warn("[HDR] the frame renders {} but the swap chain is {} (native, request {})", a_hdr ? "HDR" : "SDR", presentation.hdr10 ? "HDR10" : "SDR",
				presentation.serial);
	}

	std::optional<bool> NativePresenter::LayerVsync() const
	{
		auto* device = NativeDevice::g_device;
		if (!device)
			return std::nullopt;
		const auto adopted = AdoptedPresentation(*device);
		if (adopted.serial != RequestedSerial() || !adopted.presentationLayer)
			return std::nullopt;
		return adopted.vsync;
	}

	std::optional<bool> NativePresenter::OutputTakesHdr10() const
	{
		const auto* device = NativeDevice::g_device;
		if (!device || !device->presenter || !device->presenter->Swapchain())
			return std::nullopt;
		return device->hdr10Supported.load(std::memory_order_relaxed);
	}
}
