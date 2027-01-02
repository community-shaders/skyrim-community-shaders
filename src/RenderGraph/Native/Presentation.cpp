// The swap chain and its handle's methods, kFRAMEBUFFER's slot, and the queued, paced present.

#include "RenderGraph/Native/Presentation.h"

#include "Diagnostics/History/PresentHistory.h"
#include "I18n/I18n.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/FrameLimiter.h"
#include "RenderGraph/Native/FreeSlice.h"
#include "RenderGraph/Native/NativeDeviceInternal.h"
#include "RenderGraph/Native/PresentTrace.h"
#include "Utils/Clocks.h"
#include "Utils/SystemInfo.h"

#include <dxgi1_4.h>
// Not rhi_interop_dx12.h: its DirectX-Headers clash with this unit's Windows SDK headers.
#include <rhi_interop.h>

#include <Render/Capture/Journal.h>
#include <Resources/VersionedTexture.h>

namespace RenderGraph::Engine::Native
{
	namespace
	{
		namespace Vars = ::RenderGraph::Frame::Vars;
		namespace Revision = ::RenderGraph::Frame::Revision;

		/** @brief For the error when no swap chain can be made: Discord's capture can keep the replaced one alive, and it still holds the window. */
		std::string_view DiscordOverlayNote()
		{
			return ::GetModuleHandleW(L"DiscordHook64.dll") ? "Discord overlay: RUNNING (DiscordHook64.dll is loaded), a known cause of this error; quit Discord and try again" :
			                                                  "Discord overlay: not running";
		}

		/** @brief The back buffer format with a_format's bits. DXGI_FORMAT_UNKNOWN for formats no swap chain takes. */
		DXGI_FORMAT BackBufferFormat(rhi::Format a_format)
		{
			switch (a_format) {
			case rhi::Format::R10G10B10A2_UNorm:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			case rhi::Format::B8G8R8A8_UNorm:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case rhi::Format::R8G8B8A8_UNorm:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		/** @brief Without sRGB, so the present copies between equal formats. */
		rhi::Format SwapchainFormat(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				return rhi::Format::R10G10B10A2_UNorm;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return rhi::Format::B8G8R8A8_UNorm;
			default:
				return rhi::Format::R8G8B8A8_UNorm;
			}
		}

		double Ms(std::chrono::steady_clock::duration a_duration)
		{
			return std::chrono::duration<double, std::milli>(a_duration).count();
		}
	}

	Presentation& Presentation::Get()
	{
		static auto* const presentation = new Presentation();
		return *presentation;
	}

	void Presentation::Create(const DXGI_SWAP_CHAIN_DESC& a_desc)
	{
		// Native never takes exclusive fullscreen.
		window = a_desc.OutputWindow;
		logger::info("[Display] {}", Util::SystemInfo::WindowOutputOf(window, AdapterLuid()).Describe());
		format = BackBufferFormat(SwapchainFormat(a_desc.BufferDesc.Format));
		bufferCount = (std::max)(static_cast<uint32_t>(a_desc.BufferCount), 2u);
		width = a_desc.BufferDesc.Width;
		height = a_desc.BufferDesc.Height;
		if (!width || !height) {
			RECT client{};
			::GetClientRect(window, &client);
			width = (std::max)(static_cast<uint32_t>(client.right - client.left), 1u);
			height = (std::max)(static_cast<uint32_t>(client.bottom - client.top), 1u);
		}
		vsync = globals::features::upscaling.EffectiveVsync();
		rhi::SwapchainDesc desc{};
		desc.hwnd = window;
		desc.width = width;
		desc.height = height;
		desc.format = SwapchainFormat(format);
		desc.bufferCount = ImagesFor(vsync, false);
		desc.allowTearing = true;
		// Frame generation attaches to every swap chain made while its plugin is loaded, and this one has no presentation layer.
		Streamline::GetSingleton()->UnloadFrameGenBeforeFirstSwapchain();
		rhi::SwapchainPtr swapchain;
		rhi::Result created = g_device->Rhi().CreateSwapchain(desc, swapchain);
		if (created == rhi::Result::PresentOccluded) {
			// A minimized Vulkan window can have no swap chain, and the engine needs one now. This is the window's own thread, so it has its size
			// back when the call returns.
			logger::info("[ORG native] the game's window is minimized: restoring it for the first swap chain");
			::ShowWindow(window, SW_SHOWNOACTIVATE);
			created = g_device->Rhi().CreateSwapchain(desc, swapchain);
		}
		if (created != rhi::Result::Ok || !swapchain)
			Fail("the native swap chain", "BasicRHI could not create a swap chain on the game's window");
		// A surface without the format gets another (NVIDIA's X11 has no 10-bit format at 24-bit depth). kFRAMEBUFFER follows it: the present copies
		// bit for bit, and a 10-bit frame in 8-bit images shows as noise.
		if (const rhi::Format images = swapchain->ImageFormat(); images != rhi::Format::Unknown && images != desc.format) {
			const DXGI_FORMAT substitute = BackBufferFormat(images);
			if (substitute == DXGI_FORMAT_UNKNOWN)
				Fail("the native swap chain", fmt::format("its images have BasicRHI format {}, which no back buffer format matches", static_cast<int>(images)));
			logger::warn("[ORG native] the surface has no DXGI format {} entry; the swap chain and kFRAMEBUFFER take DXGI format {}",
				static_cast<int>(format), static_cast<int>(substitute));
			substitutedFormat = std::exchange(format, substitute);
		}
		MakePresenter(std::move(swapchain), desc.bufferCount);
		if (!SetSwapchainLatency())
			logger::error("[ORG native] the swap chain refused its frame latency");
		NoteOutcome(Outcome::Done);
		MakeBackBuffer();
		auto& chain = presenter->Swapchain();
		const auto caps = chain->Caps();
		Stage("swap chain", fmt::format("{} {}x{} DXGI format {}, {} images, tearing {}, HDR10 {}; the game asked for {} ({})", ::RenderGraph::Backend::Name(::RenderGraph::Backend::Active()), width, height,
								static_cast<int>(format), chain->ImageCount(), caps.tearing, presenter->TakesHdr10(), a_desc.Windowed ? "windowed" : "fullscreen",
								static_cast<int>(a_desc.BufferDesc.Format)));

		Revision::RegisterInputProducer("PresentationConfig", [this](const org::services::VariableSnapshot& a_values, std::uint64_t a_revision) {
			const auto wanted = a_values.Get(Vars::PresentationConfig());
			// A superseded revision's request serves the revision that replaces it.
			const bool asks = wanted != asked;
			const bool atAdoption = asks && wanted.method == FrameGen::Method::kNone && asked.method == FrameGen::Method::kNone;
			if (asks && !atAdoption)
				Request(wanted);
			Revision::InputWait wait;
			if (atAdoption) {
				wait.what = std::format("the presentation switch to {}", wanted);
			} else {
				const uint64_t serial = requested.load(std::memory_order_relaxed);
				wait.what = std::format("the swap chain for {} (request {})", wanted, serial);
				wait.poll = [this, serial](std::string&) {
					return made.load(std::memory_order_acquire) >= serial ? Revision::InputState::Ready : Revision::InputState::Pending;
				};
			}
			wait.adopt = [this, wanted, atAdoption] {
				if (atAdoption)
					Request(wanted);
				// HDR Display writes HdrEnabled and this colour space together, so one revision carries both.
				frameHdr10 = wanted.hdr;
				frameMethod.store(wanted.method, std::memory_order_release);
			};
			logger::info("[ORG native] frame revision {} {} {}", a_revision, atAdoption ? "makes at its adoption" : "waits for", wait.what);
			return wait;
		});
	}

	void Presentation::Shutdown()
	{
		if (!presenter)
			return;
		RenderGraphRuntime::Get().DrainSubmissions("the window closing", true);
		std::lock_guard guard(presentLock);
		(void)presenter->WaitPresents();
		windowCloses.store(true, std::memory_order_release);
		presenter->MarkLost();
		logger::info("[ORG native] the window closes: presents stopped after {} frames", presenter->Presents());
	}

	std::string Presentation::Describe()
	{
		if (!presenter || !OnD3D12())
			return {};
		std::string text = fmt::format("presents {} queued, {} done", queuedPresents.load(std::memory_order_relaxed), donePresents.load(std::memory_order_relaxed));
		// Not waited for: a hanging present keeps the lock, and the watchdog has a report to write.
		const std::unique_lock guard(presentLock, std::try_to_lock);
		if (!guard)
			return text + ", a present or a swap chain change is running";
		if (!presenter->Swapchain())
			return text;
		rhi::D3D12SwapchainInfo info{};
		if (!rhi::QueryNativeSwapchain(presenter->Swapchain().Get(), rhi::RHI_IID_D3D12_SWAPCHAIN, &info, sizeof(info)))
			return text;
		auto* chain = static_cast<IDXGISwapChain3*>(info.swapchain);
		if (!chain)
			return text;
		UINT last = 0;
		if (SUCCEEDED(chain->GetLastPresentCount(&last)))
			text += fmt::format("; DXGI last present count {}", last);
		// Frozen counts with presents queued mean the flip queue holds the frames.
		DXGI_FRAME_STATISTICS stats{};
		if (const HRESULT hr = chain->GetFrameStatistics(&stats); SUCCEEDED(hr))
			text += fmt::format(", frame statistics: present {} refresh {} sync refresh {}", stats.PresentCount, stats.PresentRefreshCount,
				stats.SyncRefreshCount);
		else
			text += fmt::format(", frame statistics unavailable (0x{:08X})", static_cast<std::uint32_t>(hr));
		// Shows nothing. DXGI_STATUS_OCCLUDED when the window cannot be seen.
		const HRESULT test = chain->Present(0, DXGI_PRESENT_TEST);
		text += fmt::format(", test present 0x{:08X}, window {}{}", static_cast<std::uint32_t>(test), IsIconic(window) ? "minimized" : "shown",
			GetForegroundWindow() == window ? " in the foreground" : " in the background");
		return text;
	}

	void Presentation::MakeBackBuffer()
	{
		TextureRequest request;
		request.width = width;
		request.height = height;
		request.format = format;
		request.bindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		request.name = "Native::BackBuffer";
		request.beforeGraph = true;
		std::shared_ptr<NativeResource> record;
		if (FAILED(g_device->MakeTexture(request, record)))
			RenderGraph::Fatal("native device", fmt::format("the back buffer could not be made at {}x{} (see the [ORG native] line above)", width, height));
		if (!record->graphOwned)
			RenderGraph::Fatal("native device", "the back buffer is not graph-owned, so it cannot be a version of kFRAMEBUFFER's slot");
		auto image = std::static_pointer_cast<org::GloballyIndexedResource>(record->graphOwned);
		try {
			if (!backBufferSlot) {
				backBufferSlot = org::VersionedTexture::CreateImage(std::move(image));
			} else {
				const ::RenderGraph::Frame::Boundary::Caller caller("native back buffer");
				backBufferSlot->PublishImage(std::move(image));
			}
		} catch (const std::exception& e) {
			RenderGraph::Fatal("native device", fmt::format("the back buffer could not be a version of kFRAMEBUFFER's slot: {}", e.what()));
		}
		D3D11_TEXTURE2D_DESC desc{ width, height, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT, request.bindFlags, 0, 0 };
		Tripwire::Options options;
		options.name = request.name;
		options.owner = std::move(record);
		backBuffer = Tripwire::CreateTexture2D(desc, std::move(options));
		if (!backBuffer)
			RenderGraph::Fatal("native device", "the back buffer has no handle for the engine");
	}

	Presentation::PresentSource Presentation::CurrentSource() const
	{
		PresentSource source;
		source.graph = backBufferSlot->CurrentResource();
		rhi::ResourceDesc desc{};
		if (!source.graph || !source.graph->TryGetRHIResourceDesc(desc))
			return {};
		source.width = desc.texture.width;
		source.height = desc.texture.height;
		source.hdr10 = frameHdr10;
		return source;
	}

	void Presentation::AdoptBackBufferSlot(const std::shared_ptr<org::VersionedTexture>& a_slot, winrt::com_ptr<ID3D11Texture2D> a_field)
	{
		if (setAdopted)
			RenderGraph::Fatal("native device", "the engine target set adopted the back buffer slot twice");
		if (!a_slot || a_slot != backBufferSlot)
			RenderGraph::Fatal("native device", "the engine target set's kFRAMEBUFFER is not the slot native made with the swap chain");
		if (!a_field)
			RenderGraph::Fatal("native device", "the engine target set adopted the back buffer slot without a field");
		setAdopted = true;
		// The engine released its views at DeclareSet. A queued present still holds the startup version.
		backBuffer = std::move(a_field);
		logger::info("[ORG native] the engine target set adopted kFRAMEBUFFER's slot; it makes the slot's versions from now on");
	}

	HRESULT Presentation::GetBuffer(UINT a_buffer, REFIID a_riid, void** a_out) const
	{
		if (!a_out)
			return E_POINTER;
		*a_out = nullptr;
		// FLIP_DISCARD allows only buffer 0.
		if (a_buffer != 0 || !backBuffer)
			return DXGI_ERROR_INVALID_CALL;
		return backBuffer->QueryInterface(a_riid, a_out);
	}

	void Presentation::ResizeBuffers(uint32_t a_count, uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format)
	{
		Streamline::GetSingleton()->TurnDLSSGOffBeforeSwapchainChange(false);
		if (!a_width || !a_height) {
			RECT client{};
			::GetClientRect(window, &client);
			a_width = (std::max)(static_cast<uint32_t>(client.right - client.left), 1u);
			a_height = (std::max)(static_cast<uint32_t>(client.bottom - client.top), 1u);
		}
		if (a_count)
			bufferCount = (std::max)(a_count, 2u);
		if (a_format != DXGI_FORMAT_UNKNOWN)
			if (const DXGI_FORMAT next = BackBufferFormat(SwapchainFormat(a_format)); next != format && next != substitutedFormat)
				RenderGraph::Fatal("native device", fmt::format("the swap chain was resized to DXGI format {} from {}; kFRAMEBUFFER cannot change its format",
														static_cast<int>(next), static_cast<int>(format)));
		const bool resized = a_width != width || a_height != height;
		width = a_width;
		height = a_height;
		// With the slot adopted, the engine target set makes kFRAMEBUFFER's next version and writes DisplaySize. At its size the engine takes
		// the same back buffer again. Else it released its views before this call, and a queued present still holds the old version.
		if (!setAdopted && resized) {
			backBuffer = nullptr;
			MakeBackBuffer();
		}
		logger::info("[ORG native] the engine resized to {}x{}; the swap chain follows after the queued presents, kFRAMEBUFFER {}", width, height,
			setAdopted ? "with the engine target set" :
			resized    ? "is made anew" :
						 "is kept");
		const uint64_t serial = resizesAsked.fetch_add(1, std::memory_order_acq_rel) + 1;
		RenderGraphRuntime::Get().QueueOnSubmitThread([this, a_width, a_height, serial] {
			if (resizesAsked.load(std::memory_order_acquire) != serial)
				return;
			std::lock_guard guard(presentLock);
			const bool layer = presenter->Swapchain() && presenter->Swapchain()->Caps().presentationLayer;
			NoteOutcome(presenter->Resize(ImagesFor(vsync, layer), a_width, a_height));
			resizesDone.store(serial, std::memory_order_release);
		});
	}

	void Presentation::FillDesc(DXGI_SWAP_CHAIN_DESC& a_out) const
	{
		a_out = {};
		a_out.BufferDesc.Width = width;
		a_out.BufferDesc.Height = height;
		a_out.BufferDesc.Format = format;
		a_out.SampleDesc = { 1, 0 };
		a_out.BufferUsage = DXGI_USAGE_SHADER_INPUT | DXGI_USAGE_RENDER_TARGET_OUTPUT;
		a_out.BufferCount = bufferCount;
		a_out.OutputWindow = window;
		a_out.Windowed = TRUE;
		a_out.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		a_out.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
	}

	void Presentation::SetFrameLatency(uint32_t a_frames)
	{
		frameLatency = a_frames ? a_frames : 3;
		logger::info("[ORG native] the engine set the frame latency to {}", frameLatency.load());
	}

	HRESULT Presentation::Present(UINT a_syncInterval, UINT a_flags)
	{
		if (a_flags & DXGI_PRESENT_TEST)
			return S_OK;
		if (!FrameAnchors::IsRenderOwner()) {
			// It came past CS's hook, which answers such a call itself (RenderThread::IsForeignPresent).
			static std::once_flag s_logged;
			std::call_once(s_logged, [] { logger::warn("[ORG native] thread {} presents without owning rendering: it shows nothing", ::GetCurrentThreadId()); });
			return S_OK;
		}
		g_device->immediate.ReleaseDone();
		g_device->creations.ReleaseDone();
		if (Lost()) {
			// A later present must not wait for them.
			(void)RenderGraphRuntime::Get().TakePresentWaits();
			// Frame generation can report a lost device that is not lost, and then nothing else fails and the picture stands still with no word.
			// On a real loss this frame's submissions fail first and report it.
			if (!windowCloses.load(std::memory_order_acquire))
				RenderGraphRuntime::Get().QueueOnSubmitThread([] {
					RenderGraph::Fatal("Presentation", "the swap chain no longer takes frames",
						{ .what = T("ui.fatal.present", "The game's picture can no longer be shown on the screen."),
							.advice = T("ui.fatal.present_advice", "Start the game again. If it keeps happening, turn frame generation off, or choose another kind of it.") });
				});
			return S_OK;
		}
		const auto written = Vars::Written(Vars::PresentationConfig());
		if (layerSurfaceLost.load(std::memory_order_acquire) && written.request == Vars::Adopted(Vars::PresentationConfig()).request)
			Write(written, "the window's surface was lost");
		Pace();
		// The render thread may adopt the next version before this present runs.
		auto source = CurrentSource();
		if (!source.graph) {
			Hold();
			return S_OK;
		}
		QueuePresent([this, source = std::move(source), a_syncInterval, frame = PresentTrace::Take(), queued = std::chrono::steady_clock::now(),
						 markerFrame = Streamline::GetSingleton()->MarkerFrameId(),
						 note = Diagnostics::History::Presents::Queue(Streamline::GetSingleton()->PresentedInputs())](std::chrono::steady_clock::time_point a_start) {
			ZoneScopedN("CS.Native.QueuedPresent");
			const auto waited = std::chrono::steady_clock::now();
			lagStats.Add(a_start - queued);
			// Reflex and DLSS-G read the present's frame from PresentStart.
			Streamline::GetSingleton()->SetPCLMarkerForFrame(Streamline::PclMarker::PresentStart, markerFrame);
			lastPresent = {};
			Show(a_syncInterval > 0, source);
			Streamline::GetSingleton()->SetPCLMarkerForFrame(Streamline::PclMarker::PresentEnd, markerFrame);
			taskStats.Add(std::chrono::steady_clock::now() - a_start);
			if (lastPresent.presentedNs) {
				Diagnostics::History::Presents::Presenting::Shown(note, frame, waited, lastPresent.acquireMs, lastPresent.callMs);
				PresentTrace::OnPresent(frame, lastPresent.presentedNs, lastPresent.acquireMs, lastPresent.callMs, presenter->Timeline().Get(),
					presenter->PresentValue());
			}
			LogStats();
		});
		return S_OK;
	}

	void Presentation::Hold()
	{
		if (Lost())
			return;
		Pace();
		QueuePresent([this](auto) {
			ZoneScopedN("CS.Native.HeldPresent");
			presenter->Hold();
		});
	}

	void Presentation::QueuePresent(std::function<void(std::chrono::steady_clock::time_point)> a_work)
	{
		queuedPresents.fetch_add(1, std::memory_order_relaxed);
		RenderGraphRuntime::Get().QueueOnSubmitThread([this, work = std::move(a_work), waits = RenderGraphRuntime::Get().TakePresentWaits()] {
			const Diagnostics::History::Presents::Presenting presenting;
			presentWaits.store(true, std::memory_order_release);
			const auto start = std::chrono::steady_clock::now();
			for (const auto& wait : waits)
				wait();
			{
				std::lock_guard guard(presentLock);
				work(start);
			}
			LeaveWaits();
			donePresents.fetch_add(1, std::memory_order_release);
			donePresents.notify_all();
		});
	}

	void Presentation::Pace(bool a_freeSlice)
	{
		const uint64_t queued = queuedPresents.load(std::memory_order_relaxed);
		if (donePresents.load(std::memory_order_acquire) < queued) {
			// The wait frees queued driver memory until the submission thread starts the present's copy, which a free would delay.
			if (a_freeSlice) {
				FreeSlice::Begin(FreeSlice::Window::PresentWait);
				FreeSlice::Run([this, queued] {
					return donePresents.load(std::memory_order_acquire) >= queued || !presentWaits.load(std::memory_order_acquire);
				},
					true);
			}
			{
				ZoneScopedN("CS.Native.PresentPace");
				for (auto done = donePresents.load(std::memory_order_acquire); done < queued; done = donePresents.load(std::memory_order_acquire))
					donePresents.wait(done, std::memory_order_acquire);
			}
			if (a_freeSlice)
				FreeSlice::End(leftWaitsNs.load(std::memory_order_relaxed));
		} else if (a_freeSlice) {
			FreeSlice::NoWait(FreeSlice::Window::PresentWait);
		}
		if (!queued)
			return;
		// No present is outstanding now, so nothing changes the presenter's values.
		const uint32_t latency = FrameLatency();
		if (const uint64_t paced = presenter->PaceValue(FrameLimiter::FollowsGpu() ? (std::min)(latency, 1u) : latency)) {
			// The previous present is recorded by now, so these frees overlap none.
			auto& timeline = presenter->Timeline();
			if (a_freeSlice) {
				FreeSlice::Begin(FreeSlice::Window::Pace);
				FreeSlice::Run([&timeline, paced] { return timeline->GetCompletedValue() >= paced; });
			}
			if (timeline->GetCompletedValue() < paced) {
				ZoneScopedN("CS.Native.FrameLatencyWait");
				(void)timeline->HostWait(paced);
			}
			if (a_freeSlice)
				FreeSlice::End();
		}
	}

	void Presentation::Want(FrameGen::Method a_method, bool a_vsync)
	{
		auto next = Vars::Written(Vars::PresentationConfig());
		a_vsync = a_vsync && a_method != FrameGen::Method::kNone;
		if (next.method == a_method && next.vsync == a_vsync)
			return;
		next.method = a_method;
		next.vsync = a_vsync;
		Write(next, "frame generation");
	}

	void Presentation::WantHdr(bool a_hdr)
	{
		auto next = Vars::Written(Vars::PresentationConfig());
		if (std::exchange(next.hdr, a_hdr) != a_hdr)
			Write(next, "HDR Display");
	}

	void Presentation::Write(FrameGen::PresentationConfig a_config, std::string_view a_why)
	{
		++a_config.request;
		Vars::Set(Vars::PresentationConfig(), a_config, a_why);
		logger::info("[ORG native] presentation wanted ({}): {}", a_why, std::format("{}", a_config));
	}

	void Presentation::Request(const FrameGen::PresentationConfig& a_config)
	{
		asked = a_config;
		frameMethod.store(FrameGen::Method::kNone, std::memory_order_release);
		Streamline::GetSingleton()->TurnDLSSGOffBeforeSwapchainChange(true);
		const uint64_t serial = requested.fetch_add(1, std::memory_order_acq_rel) + 1;
		RenderGraphRuntime::Get().QueueOnSubmitThread([this, a_config, serial] {
			if (requested.load(std::memory_order_acquire) != serial)
				return;
			std::lock_guard guard(presentLock);
			Replace(a_config, serial);
		});
	}

	std::optional<bool> Presentation::OutputTakesHdr10() const
	{
		if (!presenter)
			return std::nullopt;
		return takesHdr10.load(std::memory_order_relaxed);
	}

	void Presentation::NoteOutputChanged()
	{
		if (presenter)
			presenter->NoteOutputChanged();
	}

	std::string Presentation::DescribeConfig() const
	{
		return std::format("wanted {}; the frame has {}; swap chain request {} of {}", Vars::Written(Vars::PresentationConfig()), Vars::Adopted(Vars::PresentationConfig()),
			made.load(std::memory_order_relaxed), requested.load(std::memory_order_relaxed));
	}

	void Presentation::MakePresenter(rhi::SwapchainPtr a_swapchain, uint32_t a_bufferCount)
	{
		org::services::Presenter::Desc desc;
		desc.device = g_device->Rhi();
		desc.queue = g_device->graphics;
		desc.window = window;
		desc.swapchain = std::move(a_swapchain);
		desc.width = width;
		desc.height = height;
		desc.bufferCount = a_bufferCount;
		desc.format = SwapchainFormat(format);
		desc.frameLatencyWait = OnD3D12();
		desc.timeCopies = GpuTimingSource::Collecting();
		desc.name = "CS native present";
		// False once the client shut down at the window's close.
		desc.submit = [](std::span<const org::ExternalClient::Access> a_accesses, const std::function<void(rhi::CommandList&)>& a_record,
						  std::shared_ptr<const void> a_keepAlive, std::span<const rhi::TimelinePoint> a_signals) {
			return ::RenderGraph::ExternalWork::Submit("native present copy", a_accesses, a_record, std::move(a_keepAlive), a_signals);
		};
		auto& hooks = desc.hooks;
		hooks.log = [](org::services::Presenter::LogLevel a_level, const std::string& a_text) {
			switch (a_level) {
			case org::services::Presenter::LogLevel::Info:
				logger::info("[ORG native] {}", a_text);
				break;
			case org::services::Presenter::LogLevel::Warning:
				logger::warn("[ORG native] {}", a_text);
				break;
			default:
				logger::error("[ORG native] {}", a_text);
				break;
			}
		};
		hooks.fatal = [](const std::string& a_text) { RenderGraph::Fatal("native device", a_text); };
		hooks.waitsDone = [this] { LeaveWaits(); };
		hooks.afterPresent = [this](const org::services::Presenter::Presented& a_presented) {
			callStats.Add(a_presented.call);
			lastPresent = { Util::ClockNs(), Ms(a_presented.acquire), Ms(a_presented.call) };
			// The overlay's present interval and the submission thread's CPU time.
			FrameTiming::RegisterThread(FrameTiming::Thread::Submit);
			FrameTiming::OnPresented();
			if (a_presented.presents == 1)
				Stage("first present", fmt::format("{}x{}, result {}", presenter->Width(), presenter->Height(), static_cast<int>(a_presented.result)));
			// BasicRHI only queues validation messages.
			if (g_device->validation)
				g_device->Rhi().CheckDebugMessages();
		};
		hooks.copyTimed = [](uint64_t a_beginTick, uint64_t a_endTick, double a_ms) {
			GpuTimingSource::Range range;
			range.name = "native present copy";
			range.queue = GpuTimingSource::Queue::Graphics;
			// A sub-range adds a row without changing another range's self time.
			range.kind = GpuTimingSource::RangeKind::Sub;
			range.beginTick = a_beginTick;
			range.endTick = a_endTick;
			range.ms = a_ms;
			GpuTimingSource::AddExternalRange(std::move(range));
		};
		presenter = org::services::Presenter::Create(std::move(desc));
		if (!presenter)
			Fail("the native swap chain", "the present's timeline could not be made");
		if (presenter->CopiesTimed())
			logger::info("[ORG native] the present copy is timed on the GPU (\"native present copy\" in the [GpuEvents] lines)");
	}

	bool Presentation::SetSwapchainLatency()
	{
		swapchainLatency = FrameLatency();
		return presenter->Swapchain()->SetMaximumFrameLatency(swapchainLatency + 1) == rhi::Result::Ok;
	}

	uint32_t Presentation::ImagesFor(bool a_vsync, bool a_layer) const
	{
		static const auto s_least = static_cast<uint32_t>((std::min)(Switches::Number("CS_SWAPCHAIN_IMAGES", 4), std::uint64_t{ 8 }));
		const uint32_t engine = bufferCount.load(std::memory_order_relaxed);
		if (a_vsync || a_layer || ::RenderGraph::Backend::IsD3D12())
			return engine;
		return (std::max)(engine, s_least);
	}

	void Presentation::KeepImageCount()
	{
		auto& chain = presenter->Swapchain();
		if (!chain || waitingReplacement)
			return;
		if (const uint32_t wanted = ImagesFor(vsync, chain->Caps().presentationLayer); wanted != presenter->BufferCount())
			NoteOutcome(presenter->Resize(wanted, presenter->Width(), presenter->Height()));
	}

	void Presentation::Replace(const FrameGen::PresentationConfig& a_config, uint64_t a_serial)
	{
		ZoneScopedN("CS.Native.ReplacePresentation");
		if (Lost())
			return;
		waitingReplacement.reset();
		const auto start = std::chrono::steady_clock::now();
		if (!presenter->WaitPresents())
			return;
		const auto describe = [&] { return std::format("{}", a_config); };
		// The display may have changed since HDR Display asked. Then the frames composed for HDR10 are not shown, and OutputTakesHdr10 makes HDR
		// Display ask for SDR.
		bool hdr = a_config.hdr && presenter->TakesHdr10();
		rhi::SwapchainDesc desc{};
		desc.presentationLayer = a_config.method != FrameGen::Method::kNone;
		const bool syncs = desc.presentationLayer ? a_config.vsync : vsync;
		// BasicRHI picks the first present mode from allowTearing, and FidelityFX's layer bakes that mode in. Otherwise tearing stays allowed: a
		// present with vsync does not tear, and the player can switch vsync without a new swap chain.
		desc.allowTearing = !(desc.presentationLayer && syncs);
		desc.bufferCount = ImagesFor(syncs, desc.presentationLayer);
		rhi::Result created = rhi::Result::Ok;
		const auto tornDown = [&] {
			if (!Streamline::GetSingleton()->CompleteSwapchainTeardown(a_config.method, hdr))
				RenderGraph::Fatal("native device", fmt::format("frame generation's plugins could not be switched for {}", describe()));
		};
		const auto replace = [&] {
			desc.colorSpace = hdr ? rhi::SwapchainColorSpace::Hdr10St2084 : rhi::SwapchainColorSpace::SrgbNonlinear;
			return presenter->Replace(desc, desc.presentationLayer ? std::optional<bool>(syncs) : std::nullopt, tornDown, &created);
		};
		auto outcome = replace();
		// The output changed since it was asked.
		if (outcome == Outcome::ColorSpaceLost) {
			hdr = false;
			outcome = replace();
		}
		if (outcome == Outcome::Lost)
			return;
		if (outcome == Outcome::Deferred) {
			waitingReplacement = Replacement{ a_config, a_serial };
			logger::info("[ORG native] the swap chain for {} (request {}) waits for a present with a client area", describe(), a_serial);
			return;
		}
		if (outcome != Outcome::Done)
			RenderGraph::Fatal("native device", fmt::format("the swap chain could not be made for {} (BasicRHI result {}). {}", describe(), static_cast<int>(created), DiscordOverlayNote()));
		if (a_config.hdr && !hdr)
			logger::warn("[ORG native] HDR is on, but the display does not take HDR10 (ST.2084, Rec. 2020). Presenting SDR.");
		madeFor = { a_config, a_serial };
		layerSurfaceLost.store(false, std::memory_order_release);
		if (!SetSwapchainLatency())
			RenderGraph::Fatal("native device", fmt::format("the new swap chain refused a frame latency of {}", swapchainLatency + 1));
		NoteOutcome(outcome);
		// The render thread's waits before a frame change length.
		FreeSlice::ResetHistory();
		made.store(a_serial, std::memory_order_release);
		logger::info("[ORG native] swap chain made for {} (request {}): {}, {} images {}x{}, {:.1f} ms", describe(), a_serial, hdr ? "HDR10" : "SDR",
			presenter->Swapchain()->ImageCount(), presenter->Width(), presenter->Height(), Ms(std::chrono::steady_clock::now() - start));
	}

	void Presentation::Show(bool a_vsync, const PresentSource& a_source)
	{
		vsync = a_vsync;
		if (waitingReplacement && presenter->WindowDrawable()) {
			// A copy, since Replace clears it. A newer request is queued behind this present.
			if (const Replacement waiting = *waitingReplacement; waiting.serial == requested.load(std::memory_order_acquire))
				Replace(waiting.config, waiting.serial);
			else
				waitingReplacement.reset();
		}
		KeepImageCount();
		auto& chain = presenter->Swapchain();
		if (chain && swapchainLatency != FrameLatency())
			(void)SetSwapchainLatency();
		// With another colour space the picture would show HDR10's values as SDR ones or the other way round, so the screen keeps the last
		// frame until a revision brings both together.
		const bool agrees = chain && (chain->ColorSpace() == rhi::SwapchainColorSpace::Hdr10St2084) == a_source.hdr10;
		// A lost device is already reported, and the game's frame still ends.
		NoteOutcome(presenter->Present(agrees ? a_source.graph.get() : nullptr, a_source.graph, a_source.width, a_source.height, a_vsync));
		LogPacing();
		// The layer makes and shows frames of its own, on its own queues.
		if (chain && chain->Caps().presentationLayer)
			org::capture::NoteOpaque("frame generation", {});
	}

	void Presentation::NoteOutcome(Outcome a_outcome)
	{
		if (const bool takes = presenter->TakesHdr10(); takesHdr10.exchange(takes, std::memory_order_relaxed) != takes)
			logger::info("[ORG native] the display {} HDR10 now", takes ? "takes" : "does not take");
		if (a_outcome != Outcome::SurfaceLost)
			return;
		if (madeFor.config.method == FrameGen::Method::kNone) {
			logger::warn("[ORG native] the window's surface is lost; the next present makes the swap chain again");
			waitingReplacement = madeFor;
		} else if (!layerSurfaceLost.exchange(true, std::memory_order_acq_rel)) {
			logger::warn("[ORG native] the window's surface is lost; frame generation's swap chain has to be made again");
		}
	}

	void Presentation::LeaveWaits()
	{
		if (!presentWaits.load(std::memory_order_relaxed))
			return;
		leftWaitsNs.store(Util::ClockNs(), std::memory_order_relaxed);
		presentWaits.store(false, std::memory_order_release);
	}

	void Presentation::LogPacing()
	{
		auto& chain = presenter->Swapchain();
		if (!chain)
			return;
		const auto caps = chain->Caps();
		const std::tuple now{ chain->ImageCount(), std::string_view(caps.presentMode), caps.lateAcquire, caps.presentationLayer };
		static std::optional<std::tuple<uint32_t, std::string_view, bool, bool>> s_logged;
		if (s_logged == now)
			return;
		s_logged = now;
		logger::info("[Pacing] {} images (the game asked for {}), present mode {}, image acquired {}, presentation layer {}, CS's limiter {}", chain->ImageCount(),
			bufferCount.load(), caps.presentMode, caps.lateAcquire ? "at its first use" : "after the present before", caps.presentationLayer,
			FrameLimiter::On() ? "on" : "off");
	}

	void Presentation::StepStats::Add(std::chrono::steady_clock::duration a_duration)
	{
		const double ms = Ms(a_duration);
		++count;
		totalMs += ms;
		maxMs = (std::max)(maxMs, ms);
	}

	std::string Presentation::StepStats::Take()
	{
		const auto text = fmt::format("{:.2f} ms (at most {:.2f})", count ? totalMs / static_cast<double>(count) : 0.0, maxMs);
		*this = {};
		return text;
	}

	void Presentation::LogStats()
	{
		static auto s_last = std::chrono::steady_clock::now();
		const auto now = std::chrono::steady_clock::now();
		if (now - s_last < std::chrono::seconds(10))
			return;
		const double seconds = std::chrono::duration<double>(now - s_last).count();
		s_last = now;
		const auto count = taskStats.count;
		const auto lag = lagStats.Take();
		const auto task = taskStats.Take();
		const auto slots = RenderGraphRuntime::Get().TakeSlotWaits();
		logger::info("[ORG native] queued presents: {:.1f}/s; swap chain Present {}, the whole present {}, queued to run {}; {}; waits for a frame slot: {}, {:.2f} ms",
			static_cast<double>(count) / seconds, callStats.Take(), task, lag, PresentTrace::TakeSummary(), slots.count, slots.ns / 1e6);
	}

	namespace detail
	{
		namespace
		{
			/** @brief a_adapter's output that shows a_monitor, or null. An empty a_first gets its first output. */
			winrt::com_ptr<IDXGIOutput> OutputOf(IDXGIAdapter& a_adapter, HMONITOR a_monitor, winrt::com_ptr<IDXGIOutput>& a_first)
			{
				winrt::com_ptr<IDXGIOutput> output;
				for (UINT i = 0; SUCCEEDED(a_adapter.EnumOutputs(i, output.put())); ++i, output = nullptr) {
					DXGI_OUTPUT_DESC desc{};
					if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == a_monitor)
						return output;
					if (!a_first)
						a_first = output;
				}
				return nullptr;
			}
		}

		HRESULT SwapChainGetContainingOutput(IDXGIOutput** a_out)
		{
			if (!a_out)
				return E_POINTER;
			*a_out = nullptr;
			const HMONITOR monitor = ::MonitorFromWindow(Presentation::Get().Window(), MONITOR_DEFAULTTONEAREST);
			winrt::com_ptr<IDXGIOutput> first;
			if (g_device->adapter)
				if (auto output = OutputOf(*g_device->adapter, monitor, first)) {
					*a_out = output.detach();
					return S_OK;
				}
			// With several GPUs the monitor can hang on another one, whose output has the right size, refresh rate and HDR state. A new factory also
			// lists what was plugged in since the start.
			winrt::com_ptr<IDXGIFactory1> factory;
			if (SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) {
				winrt::com_ptr<IDXGIAdapter> adapter;
				for (UINT i = 0; SUCCEEDED(factory->EnumAdapters(i, adapter.put())); ++i, adapter = nullptr) {
					winrt::com_ptr<IDXGIOutput> other;
					if (auto output = OutputOf(*adapter, monitor, other)) {
						*a_out = output.detach();
						return S_OK;
					}
				}
			}
			// No GPU lists the window's monitor: one of this GPU's outputs has to do. Logged once per monitor.
			static std::atomic<HMONITOR> logged{ nullptr };
			if (logged.exchange(monitor, std::memory_order_relaxed) != monitor)
				logger::warn("[Display] the game asked for the window's output, and got {}: {}",
					first ? "the first output of its own GPU instead" : "none", Util::SystemInfo::WindowOutputOf(Presentation::Get().Window(), AdapterLuid()).Describe());
			if (!first)
				return DXGI_ERROR_NOT_FOUND;
			*a_out = first.detach();
			return S_OK;
		}

		HRESULT SwapChainGetFactory(REFIID a_riid, void** a_out)
		{
			if (!a_out)
				return E_POINTER;
			*a_out = nullptr;
			return g_device->adapter ? g_device->adapter->GetParent(a_riid, a_out) : DXGI_ERROR_NOT_FOUND;
		}
	}
}
