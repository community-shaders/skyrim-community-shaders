// Submission and presentation: debug labels, commands outside the graphs (EmitCommands), the swap chain and its handle's
// methods, kFRAMEBUFFER's slot and back buffer, and the present itself (queued on the submission thread, paced, timed).

#include "RenderGraph/Native/NativeDeviceInternal.h"
#include "RenderGraph/Native/FreeSlice.h"
#include <Render/Capture/Journal.h>
#include "StallProbe.h"

namespace RenderGraph::Engine::Native
{
	namespace
	{
		/**
		 * @brief The size the engine's last resize asked for, width in the low word, once the set owns the back buffer. Zero before.
		 * The engine reads its size from GetBuffer's description, which is kFRAMEBUFFER's adopted one, so the set writes this instead.
		 */
		std::atomic<std::uint64_t> g_engineExtent{ 0 };

		/**
		 * @brief Whether Discord's overlay is in the game, for the error when no swap chain can be made. Its capture can keep the
		 * replaced swap chain alive, which still holds the window, and then the window takes no new one.
		 */
		std::string_view DiscordOverlayNote()
		{
			return ::GetModuleHandleW(L"DiscordHook64.dll") ? "Discord overlay: RUNNING (DiscordHook64.dll is loaded), a known cause of this error; quit Discord and try again" :
			                                                  "Discord overlay: not running";
		}
	}

	namespace detail
	{
		/** @brief Starts a debug label so crash markers name the work. A no-op where unsupported. */
		void BeginLabel(rhi::CommandList& a_list, const std::string& a_label)
		{
			static constexpr float kColor[4] = { 0.4f, 0.7f, 1.0f, 1.0f };
			if (a_list.SupportsDebugLabels())
				a_list.vt->beginDebugLabel(&a_list, kColor, a_label.c_str());
		}

		void EndLabel(rhi::CommandList& a_list)
		{
			if (a_list.SupportsDebugLabels())
				a_list.vt->endDebugLabel(&a_list);
		}

		bool NativeState::MakeBackBuffer()
		{
			TextureRequest request;
			request.width = width;
			request.height = height;
			request.format = format;
			request.bindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			request.name = "Native::BackBuffer";
			request.beforeGraph = true;
			std::shared_ptr<NativeResource> record;
			if (FAILED(MakeTexture(request, record)))
				return false;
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
			return backBuffer != nullptr;
		}

		bool NativeState::MakePresenter(rhi::SwapchainPtr a_swapchain, uint32_t a_width, uint32_t a_height, uint32_t a_bufferCount)
		{
			org::services::Presenter::Desc desc;
			desc.device = Rhi();
			desc.queue = graphics;
			desc.window = window;
			desc.swapchain = std::move(a_swapchain);
			desc.width = a_width;
			desc.height = a_height;
			desc.bufferCount = a_bufferCount;
			desc.format = swapchainFormat;
			desc.frameLatencyWait = OnD3D12();
			desc.timeCopies = GpuTimingSource::Collecting();
			desc.name = "CS native present";
			// False once the client shut down at the window's close: nothing is shown any more.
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
			// The present's own waits are over: from here the submission thread records the copy and presents.
			hooks.waitsDone = [this] { LeaveWaiting(); };
			hooks.beforePresent = [](uint64_t a_presents) {
				if (a_presents % 600 == 0)
					::RenderGraph::RawAccess::Summary();
			};
			hooks.afterPresent = [this](const org::services::Presenter::Presented& a_presented) {
				presentCallStats.Add(a_presented.call);
				// The overlay's present interval and the submission thread's CPU time (FrameTiming).
				FrameTiming::RegisterThread(FrameTiming::Thread::Submit);
				FrameTiming::OnPresented();
				if (a_presented.presents == 1)
					Stage("first present", fmt::format("{}x{}, result {}", width, height, static_cast<int>(a_presented.result)));
				// BasicRHI only queues validation messages. They reach the log when drained.
				if (validation)
					Rhi().CheckDebugMessages();
			};
			hooks.copyTimed = [](uint64_t a_beginTick, uint64_t a_endTick, double a_ms) {
				GpuTimingSource::Range range;
				range.name = "native present copy";
				range.queue = GpuTimingSource::Queue::Graphics;
				// A sub-range keeps it out of the queue's walk, so it adds a row and changes no other range's self time.
				range.kind = GpuTimingSource::RangeKind::Sub;
				range.beginTick = a_beginTick;
				range.endTick = a_endTick;
				range.ms = a_ms;
				GpuTimingSource::AddExternalRange(std::move(range));
			};
			presenter = org::services::Presenter::Create(std::move(desc));
			if (!presenter)
				return false;
			if (presenter->CopiesTimed())
				logger::info("[ORG native] the present copy is timed on the GPU (\"native present copy\" in the [GpuEvents] lines)");
			return true;
		}

		NativeState::PresentSource NativeState::CurrentSource() const
		{
			PresentSource source;
			source.graph = backBufferSlot->CurrentResource();
			rhi::ResourceDesc desc{};
			if (!source.graph || !source.graph->TryGetRHIResourceDesc(desc))
				return {};
			source.width = desc.texture.width;
			source.height = desc.texture.height;
			return source;
		}

		void NativeState::AdoptBackBufferSlot(const std::shared_ptr<org::VersionedTexture>& a_slot, winrt::com_ptr<ID3D11Texture2D> a_field)
		{
			std::lock_guard guard(presentLock);
			if (setAdopted)
				RenderGraph::Fatal("native device", "the engine target set adopted the back buffer slot twice");
			if (!a_slot || a_slot != backBufferSlot)
				RenderGraph::Fatal("native device", "the engine target set's kFRAMEBUFFER is not the slot native made with the swap chain");
			if (!a_field)
				RenderGraph::Fatal("native device", "the engine target set adopted the back buffer slot without a field");
			setAdopted = true;
			// The engine released its views of the startup version at DeclareSet. A present still queued holds that version until it ran.
			backBuffer = std::move(a_field);
			logger::info("[ORG native] the engine target set adopted kFRAMEBUFFER's slot; it makes the slot's versions from now on");
		}

		void NativeState::WaitPresents()
		{
			(void)presenter->WaitPresents();
		}

		HRESULT NativeState::Resize(uint32_t a_count, uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_format, ResizeRequest& a_request)
		{
			if (!a_width || !a_height) {
				RECT client{};
				::GetClientRect(window, &client);
				a_width = (std::max)(static_cast<uint32_t>(client.right - client.left), 1u);
				a_height = (std::max)(static_cast<uint32_t>(client.bottom - client.top), 1u);
			}
			if (a_count)
				bufferCount = (std::max)(a_count, 2u);
			const DXGI_FORMAT previousFormat = format;
			if (a_format != DXGI_FORMAT_UNKNOWN)
				format = a_format == substitutedFormat ? previousFormat : a_format;
			// Every version of the slot has the first one's format.
			if (format != previousFormat)
				RenderGraph::Fatal("native device", fmt::format("the swap chain was resized to DXGI format {} from {}; kFRAMEBUFFER cannot change its format",
					static_cast<int>(format), static_cast<int>(previousFormat)));
			const bool keepBackBuffer = backBuffer && a_width == width && a_height == height;
			width = a_width;
			height = a_height;
			a_request = { bufferCount, width, height, resizesAsked.fetch_add(1, std::memory_order_acq_rel) + 1 };
			// The engine target set makes kFRAMEBUFFER's next version on the revision lane, so only the swap chain follows.
			if (setAdopted) {
				// The set writes DisplaySize from the engine's new targets.
				logger::info("[ORG native] the engine resized to {}x{}; the swap chain follows after the queued presents, kFRAMEBUFFER with the engine target set",
					width, height);
				return S_OK;
			}
			// Nothing the frame binds changes when the size and format stay: the engine takes the same back buffer again.
			if (keepBackBuffer) {
				logger::info("[ORG native] the engine resized at its size {}x{}; the back buffer is kept", width, height);
				return S_OK;
			}
			// Before the set adopted the slot: the engine released its views before ResizeBuffers, so the old version's handle goes now.
			// A present still queued holds the old version until it ran.
			backBuffer = nullptr;
			if (!MakeBackBuffer()) {
				logger::error("[ORG native] kFRAMEBUFFER's next version could not be made at {}x{}", width, height);
				return E_OUTOFMEMORY;
			}
			// DisplaySize is the set's to write (DeclareSet), so nothing reads this size before it.
			logger::info("[ORG native] kFRAMEBUFFER's next version is made at {}x{}; the swap chain follows after the queued presents", width, height);
			return S_OK;
		}

		void NativeState::QueueSwapchainResize(const ResizeRequest& a_request)
		{
			RenderGraphRuntime::Get().QueueOnSubmitThread([this, a_request] {
				std::lock_guard guard(presentLock);
				if (resizesAsked.load(std::memory_order_acquire) != a_request.serial)
					return;
				ResizeSwapchain(a_request.count, a_request.width, a_request.height);
			});
		}

		void NativeState::ResizeSwapchain(uint32_t a_count, uint32_t a_width, uint32_t a_height)
		{
			(void)presenter->Resize(a_count, a_width, a_height);
		}

		void NativeState::LeaveWaiting()
		{
			const uint64_t waiting = waitingPresent.load(std::memory_order_relaxed);
			if (!waiting)
				return;
			leftWaitingNs[(waiting - 1) % kPacedPresents].store(
				std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
			waitingPresent.store(0, std::memory_order_release);
		}

		void NativeState::PublishPresentation(uint64_t a_serial, bool a_vsync)
		{
			// Another swap chain or vsync: the render thread's waits before a frame change length.
			FreeSlice::ResetHistory();
			auto& swapchain = presenter->Swapchain();
			const bool hdr10 = swapchain->ColorSpace() == rhi::SwapchainColorSpace::Hdr10St2084;
			const bool layer = swapchain->Caps().presentationLayer;
			// HDR10's images are 10-bit, and the present copies kFRAMEBUFFER bit for bit: a kFRAMEBUFFER the surface made 8-bit has no HDR10.
			hdr10Supported.store(presenter->Hdr10Usable(format == DXGI_FORMAT_R10G10B10A2_UNORM), std::memory_order_relaxed);
			std::lock_guard guard(presentationLock);
			adoptedPresentation.serial = a_serial;
			adoptedPresentation.format = static_cast<std::uint32_t>(hdr10 ? rhi::Format::R10G10B10A2_UNorm : swapchainFormat);
			adoptedPresentation.hdr10 = hdr10;
			adoptedPresentation.presentationLayer = layer;
			adoptedPresentation.vsync = a_vsync;
		}

		void NativeState::ReplacePresentation(const FrameGen::PresentationConfig& a_config, uint64_t a_serial)
		{
			ZoneScopedN("CS.Native.ReplacePresentation");
			const auto describe = [&] {
				return fmt::format("frame generation {}, {}, vsync {}, tearing {}", static_cast<int>(a_config.method), a_config.hdr ? "HDR10" : "SDR",
					a_config.vsync, a_config.tearing);
			};
			if (Lost())
				return;
			const auto start = std::chrono::steady_clock::now();
			WaitPresents();
			if (Lost())
				return;
			// HDR10 the output cannot show presents SDR, and so does a kFRAMEBUFFER the surface made 8-bit: HDR10's images are 10-bit,
			// and the present copies bit for bit.
			const bool hdr = a_config.hdr && presenter->Hdr10Usable(format == DXGI_FORMAT_R10G10B10A2_UNORM);
			if (a_config.hdr && !hdr)
				logger::warn("[ORG native] HDR is on, but the display path does not take HDR10 (ST.2084, Rec. 2020){}. Presenting SDR.",
					format == DXGI_FORMAT_R10G10B10A2_UNORM ? "" : ", and kFRAMEBUFFER is not 10-bit");
			// The presenter keeps the window, size, image count and format.
			rhi::SwapchainDesc desc{};
			desc.presentationLayer = a_config.method != FrameGen::Method::kNone;
			// A layer bakes the present mode in (FidelityFX's swap chain does), so make it with the mode the vsync asks for.
			// BasicRHI picks the first mode from allowTearing.
			desc.allowTearing = a_config.tearing && !(desc.presentationLayer && a_config.vsync);
			desc.colorSpace = hdr ? rhi::SwapchainColorSpace::Hdr10St2084 : rhi::SwapchainColorSpace::SrgbNonlinear;
			// The step gets this request's method: the render thread may already want a frame generation plugin for a later request, and a
			// plugin loaded now would wrap a swap chain that BasicRHI was not told has a layer.
			const auto tornDown = [&] {
				const auto step = FrameGen::NativePresenter::Get().TornDown();
				if (step && !step(a_config.method))
					RenderGraph::Fatal("native device", fmt::format("the presentation's torn-down step failed for {}", describe()));
			};
			// A presentation layer keeps the vsync it was made for in its presents.
			rhi::Result created = rhi::Result::Ok;
			const auto replaced = presenter->Replace(desc, desc.presentationLayer ? std::optional<bool>(a_config.vsync) : std::nullopt, tornDown, &created);
			if (replaced == org::services::Presenter::Outcome::Failed)
				RenderGraph::Fatal("native device", fmt::format("the swap chain could not be made for {} (BasicRHI result {}). {}", describe(), static_cast<int>(created), DiscordOverlayNote()));
			if (replaced != org::services::Presenter::Outcome::Done)
				return;
			if (!SetSwapchainLatency())
				RenderGraph::Fatal("native device", fmt::format("the new swap chain refused a frame latency of {}", frameLatency + 1));
			PublishPresentation(a_serial, a_config.vsync);
			FrameGen::NativePresenter::Get().Replaced(a_serial);
			logger::info("[ORG native] presentation replaced (request {}): {}; {} images {}x{}, presentation layer {}, {:.1f} ms", a_serial, describe(),
				presenter->Swapchain()->ImageCount(), presenter->Width(), presenter->Height(), desc.presentationLayer,
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
		}

		HRESULT NativeState::Present(UINT a_syncInterval, UINT a_flags)
		{
			if (a_flags & DXGI_PRESENT_TEST)
				return S_OK;
			// Once a frame, what finished context work kept goes.
			if (g_device)
				g_device->immediate.ReleaseDone();
			if (RenderGraphRuntime::Get().QueuesPresent())
				return QueuePresent(a_syncInterval);
			// The render owner's epochs must reach the queue before this present, and so must what they wait for. Nothing is queued
			// before the graph host exists.
			RenderGraphRuntime::Get().DrainSubmissions("the present", true);
			for (const auto& wait : RenderGraphRuntime::Get().TakePresentWaits())
				wait();
			std::lock_guard guard(presentLock);
			return PresentLocked(a_syncInterval, CurrentSource());
		}

		bool NativeState::SetSwapchainLatency()
		{
			return presenter && presenter->Swapchain() && presenter->Swapchain()->SetMaximumFrameLatency(frameLatency + 1) == rhi::Result::Ok;
		}

		void NativeState::PaceQueuedPresent(bool a_freeSlice)
		{
			// Pace before taking presentLock. The previous present holds it through its frame latency wait.
			const uint64_t queued = queuedPresents.load(std::memory_order_relaxed);
			if (donePresents.load(std::memory_order_acquire) < queued) {
				// The wait's first part frees queued driver memory while the submission thread is still in the present's own waits. Once
				// it starts the present's copy, a free would delay that copy: the slice stops there.
				const bool slice = a_freeSlice;
				if (slice) {
					FreeSlice::Begin(FreeSlice::Window::PresentWait);
					struct Ready
					{
						NativeState* state;
						uint64_t queued;
					} ready{ this, queued };
					FreeSlice::Run([](void* a_ctx) {
						const auto& r = *static_cast<Ready*>(a_ctx);
						return r.state->donePresents.load(std::memory_order_acquire) >= r.queued || r.state->waitingPresent.load(std::memory_order_acquire) != r.queued;
					}, &ready, true);
				}
				{
					ZoneScopedN("CS.Native.PresentPace");
					const auto began = StallProbe::On() ? StallProbe::ClockNs() : 0;
					for (auto done = donePresents.load(std::memory_order_acquire); done < queued; done = donePresents.load(std::memory_order_acquire))
						donePresents.wait(done, std::memory_order_acquire);
					if (began)
						StallProbe::OnQueuedPresentWait(StallProbe::ClockNs() - began);
				}
				if (slice)
					FreeSlice::End(leftWaitingNs[(queued - 1) % kPacedPresents].load(std::memory_order_acquire));
			} else if (a_freeSlice) {
				FreeSlice::NoWait(FreeSlice::Window::PresentWait);
			}
			uint32_t latency = 0;
			{
				std::lock_guard guard(presentLock);
				latency = (std::min)(frameLatency, kPacedPresents - 2);
			}
			if (queued > latency) {
				const uint64_t paced = queued - 1 - latency;
				const uint64_t copy = pacedCopies[paced % kPacedPresents].load(std::memory_order_acquire);
				// The wait's first part frees queued driver memory, in a budget under the wait the slice predicts. The submission
				// thread has finished the previous present by now, so the frees overlap no present recording.
				auto& presentTimeline = presenter->Timeline();
				const bool slice = a_freeSlice && copy && presentTimeline;
				if (slice) {
					FreeSlice::Begin(FreeSlice::Window::Pace);
					struct Ready
					{
						rhi::Timeline* timeline;
						uint64_t copy;
					} ready{ &presentTimeline.Get(), copy };
					FreeSlice::Run([](void* a_ctx) {
						const auto& r = *static_cast<Ready*>(a_ctx);
						return r.timeline->GetCompletedValue() >= r.copy;
					}, &ready);
				}
				if (copy && presentTimeline && presentTimeline->GetCompletedValue() < copy) {
					ZoneScopedN("CS.Native.FrameLatencyWait");
					(void)presentTimeline->HostWait(copy);
				}
				if (slice)
					FreeSlice::End();
			}
		}

		HRESULT NativeState::QueuePresent(UINT a_syncInterval)
		{
			PaceQueuedPresent();
			// This frame's, taken also when nothing presents: a later present must not wait for them.
			auto waits = RenderGraphRuntime::Get().TakePresentWaits();
			const uint64_t queued = queuedPresents.load(std::memory_order_relaxed);
			PresentSource source;
			{
				std::lock_guard guard(presentLock);
				if (Lost() || !backBuffer)
					return S_OK;
				// The version current now, since the render thread may adopt the next one before this present runs.
				source = CurrentSource();
				if (!source.graph)
					return S_OK;
			}
			queuedPresents.store(queued + 1, std::memory_order_relaxed);
			RenderGraphRuntime::Get().QueueOnSubmitThread([this, source = std::move(source), a_syncInterval, queued, waits = std::move(waits),
															  asked = std::chrono::steady_clock::now(),
															  markerFrame = Streamline::PresentMarkersOnSubmit() ? Streamline::GetSingleton()->MarkerFrameId() : 0u] {
				ZoneScopedN("CS.Native.QueuedPresent");
				waitingPresent.store(queued + 1, std::memory_order_release);
				const auto start = std::chrono::steady_clock::now();
				presentLagStats.Add(start - asked);
				for (const auto& wait : waits)
					wait();
				{
					std::lock_guard guard(presentLock);
					const uint64_t before = presenter->PresentValue();
					// Reflex and DLSS-G read the present's frame from PresentStart: set here, where the frame presents.
					if (markerFrame)
						Streamline::GetSingleton()->SetPCLMarkerForFrame(Streamline::PclMarker::PresentStart, markerFrame);
					(void)PresentLocked(a_syncInterval, source);
					if (markerFrame)
						Streamline::GetSingleton()->SetPCLMarkerForFrame(Streamline::PclMarker::PresentEnd, markerFrame);
					presentTaskStats.Add(std::chrono::steady_clock::now() - start);
					LogPresentStats();
					const uint64_t after = presenter->PresentValue();
					pacedCopies[queued % kPacedPresents].store(after != before ? after : 0, std::memory_order_release);
				}
				LeaveWaiting();
				donePresents.fetch_add(1, std::memory_order_release);
				donePresents.notify_all();
			});
			return S_OK;
		}

		void NativeState::LogPresentStats()
		{
			static auto s_last = std::chrono::steady_clock::now();
			const auto now = std::chrono::steady_clock::now();
			if (now - s_last < std::chrono::seconds(10))
				return;
			const double seconds = std::chrono::duration<double>(now - s_last).count();
			s_last = now;
			const auto count = presentTaskStats.count;
			const auto lag = presentLagStats.Take();
			const auto task = presentTaskStats.Take();
			logger::info("[ORG native] queued presents: {:.1f}/s; swap chain Present {}, the whole present {}, queued to run {}",
				static_cast<double>(count) / seconds, presentCallStats.Take(), task, lag);
		}

		HRESULT NativeState::PresentLocked(UINT a_syncInterval, const PresentSource& a_source)
		{
			// The slot is the graph's, so the copy always goes through the ledger. A lost device is already reported, and the game's
			// frame still ends.
			(void)presenter->Present(backBuffer && a_source.graph ? a_source.graph.get() : nullptr, a_source.graph, a_source.width, a_source.height,
				a_syncInterval > 0);
			// The vendor's present makes and shows frames of its own, on its own queues.
			if (auto&& chain = presenter->Swapchain(); chain && chain->Caps().presentationLayer)
				org::capture::NoteOpaque("frame generation", {});
			return S_OK;
		}

		void NativeState::FillDesc(DXGI_SWAP_CHAIN_DESC& a_out) const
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

		/** @brief The swap chain's format without sRGB, so the present's copy is between equal formats. */
		DXGI_FORMAT BackBufferFormat(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			default:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			}
		}

		HRESULT SwapChainPresent(UINT a_syncInterval, UINT a_flags)
		{
			return g_device->Present(a_syncInterval, a_flags);
		}

		HRESULT SwapChainGetBuffer(UINT a_buffer, REFIID a_riid, void** a_out)
		{
			if (!a_out)
				return E_POINTER;
			*a_out = nullptr;
			// FLIP_DISCARD allows only buffer 0, as with DXGI.
			if (a_buffer != 0 || !g_device->backBuffer)
				return DXGI_ERROR_INVALID_CALL;
			return g_device->backBuffer->QueryInterface(a_riid, a_out);
		}

		/** @brief Runs the presentation's leaving step (NativePresenter::SetTornDown sets it) on this thread. */
		void RunPresentationLeaving()
		{
			std::function<void()> leaving;
			{
				std::lock_guard guard(g_device->presentationLock);
				leaving = g_device->leaving;
			}
			if (leaving)
				leaving();
		}

		HRESULT SwapChainResizeBuffers(UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT)
		{
			// The engine passes 0x0, which means the window's client area, as with DXGI.
			UINT wantedWidth = a_width, wantedHeight = a_height;
			if (!wantedWidth || !wantedHeight) {
				RECT client{};
				::GetClientRect(g_device->window, &client);
				wantedWidth = (std::max)(static_cast<UINT>(client.right - client.left), 1u);
				wantedHeight = (std::max)(static_cast<UINT>(client.bottom - client.top), 1u);
			}
			RunPresentationLeaving();
			// The render thread only takes the new size. The submission thread resizes the swap chain after the queued presents.
			NativeState::ResizeRequest request;
			HRESULT result;
			{
				std::lock_guard guard(g_device->presentLock);
				result = g_device->Resize(a_count, a_width, a_height, a_format == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_UNKNOWN : BackBufferFormat(a_format), request);
			}
			if (SUCCEEDED(result)) {
				g_device->QueueSwapchainResize(request);
				// The engine's size state follows the request; the swap chain follows on the submission thread.
				if (g_device->setAdopted)
					g_engineExtent.store(std::uint64_t(wantedWidth) | (std::uint64_t(wantedHeight) << 32), std::memory_order_release);
			}
			return result;
		}

		HRESULT SwapChainGetDesc(DXGI_SWAP_CHAIN_DESC* a_out)
		{
			g_device->FillDesc(*a_out);
			return S_OK;
		}

		HRESULT SwapChainGetContainingOutput(IDXGIOutput** a_out)
		{
			if (!a_out)
				return E_POINTER;
			*a_out = nullptr;
			if (!g_device->adapter)
				return DXGI_ERROR_NOT_FOUND;
			// Prefer the output whose monitor holds most of the window.
			const HMONITOR monitor = ::MonitorFromWindow(g_device->window, MONITOR_DEFAULTTONEAREST);
			winrt::com_ptr<IDXGIOutput> first;
			for (UINT i = 0;; ++i) {
				winrt::com_ptr<IDXGIOutput> output;
				if (FAILED(g_device->adapter->EnumOutputs(i, output.put())))
					break;
				DXGI_OUTPUT_DESC desc{};
				if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
					*a_out = output.detach();
					return S_OK;
				}
				if (!first)
					first = output;
			}
			if (!first)
				return DXGI_ERROR_NOT_FOUND;
			*a_out = first.detach();
			return S_OK;
		}
	}

	std::shared_ptr<org::VersionedTexture> BackBufferSlot()
	{
		return g_device ? g_device->backBufferSlot : nullptr;
	}

	void AdoptBackBufferSlot(const std::shared_ptr<org::VersionedTexture>& a_slot, winrt::com_ptr<ID3D11Texture2D> a_field)
	{
		if (!g_device)
			return;
		g_device->AdoptBackBufferSlot(a_slot, std::move(a_field));
	}

	DXGI_FORMAT DeclaredBackBufferFormat()
	{
		return g_device ? g_device->format : DXGI_FORMAT_UNKNOWN;
	}

	void ResizeSwapChain(std::uint32_t a_width, std::uint32_t a_height)
	{
		// The engine's ResizeBuffers path at the size given: kept count and format.
		if (FAILED(SwapChainResizeBuffers(0, a_width, a_height, DXGI_FORMAT_UNKNOWN, 0)))
			RenderGraph::Fatal("native device", fmt::format("the swap chain could not take the window's size {}x{}", a_width, a_height));
	}

	bool EngineSwapChainExtent(std::uint32_t& a_width, std::uint32_t& a_height)
	{
		const std::uint64_t extent = g_engineExtent.load(std::memory_order_acquire);
		if (!extent)
			return false;
		a_width = static_cast<std::uint32_t>(extent);
		a_height = static_cast<std::uint32_t>(extent >> 32);
		return true;
	}

	HRESULT Present(UINT a_syncInterval, UINT a_flags)
	{
		return g_device ? g_device->Present(a_syncInterval, a_flags) : E_FAIL;
	}

	void PacePresent()
	{
		if (g_device && RenderGraphRuntime::Get().QueuesPresent())
			g_device->PaceQueuedPresent(FreeSlice::On());
	}

	bool EmitCommands(void (*a_record)(void*, rhi::CommandList&), void* a_user, const rhi::TimelinePoint* a_waits, std::uint32_t a_waitCount,
		const rhi::TimelinePoint* a_signals, std::uint32_t a_signalCount, const char* a_label)
	{
		if (!g_device)
			return false;
		const std::string label = a_label ? a_label : "CS native commands";
		Immediate::Work work;
		work.waits = { a_waits, a_waitCount };
		work.signals = { a_signals, a_signalCount };
		// a_record starts with nothing bound.
		work.bindHeaps = false;
		// Full barriers make every access before and after visible, as DXVK's stream would.
		const auto record = [&](rhi::CommandList& a_list, const Immediate::Descriptors&) {
			auto full = rhi::FullMemoryBarrier();
			rhi::BarrierBatch barriers{};
			barriers.globals = { &full, 1u };
			a_list.Barriers(barriers);
			if (a_record)
				a_record(a_user, a_list);
			a_list.Barriers(barriers);
		};
		// The render owner's commands go onto the submission thread's queue, after its epochs, so it does not wait for them. They use
		// no context slot: no descriptors, and no value on the context's timeline.
		if (RenderGraphRuntime::Get().QueuesSubmissions())
			return ::RenderGraph::ExternalWork::SubmitInOrder(label, {}, [&](rhi::CommandList& a_list) {
				BeginLabel(a_list, label);
				record(a_list, {});
				EndLabel(a_list);
			}, {}, work.signals, work.waits);
		// a_record runs exactly once on true and never on false.
		return g_device->immediate.Run(label, work, record, {}) != 0;
	}
}
