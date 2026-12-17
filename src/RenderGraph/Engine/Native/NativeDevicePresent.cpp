// Submission and presentation: debug labels, commands outside the graphs (EmitCommands), the swap chain and its handle's
// methods, kFRAMEBUFFER's slot and back buffer, and the present itself (queued on the submission thread, paced, timed).

#include "RenderGraph/Engine/Native/NativeDeviceInternal.h"
#include "RenderGraph/Engine/Native/FreeSlice.h"
#include "RenderGraph/SubmitTraceFile.h"

namespace RenderGraph::Engine::Native
{
	namespace
	{
		/**
		 * @brief The size the engine's last resize asked for, width in the low word, once the set owns the back buffer. Zero before.
		 * The engine reads its size from GetBuffer's description, which is kFRAMEBUFFER's adopted one, so the set writes this instead.
		 */
		std::atomic<std::uint64_t> g_engineExtent{ 0 };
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

		bool NativeState::MakePresentObjects()
		{
			if (Rhi().CreateTimeline(presentTimeline, 0, "CS native present") != rhi::Result::Ok || !presentTimeline)
				return false;
			MakePresentTimer();
			return true;
		}

		void NativeState::MakePresentTimer()
		{
			if (!GpuTimingSource::Collecting())
				return;
			rhi::QueryPoolDesc desc{};
			desc.type = rhi::QueryType::Timestamp;
			desc.count = kPresentSlots * 2;
			const uint64_t ticksPerSecond = Rhi().GetTimestampCalibration(rhi::QueueKind::Graphics).ticksPerSecond;
			if (!ticksPerSecond || Rhi().CreateQueryPool(desc, presentTimer.pool) != rhi::Result::Ok || !presentTimer.pool) {
				logger::warn("[ORG native] the present copy has no GPU timer: the timestamp queries could not be made");
				presentTimer = {};
				return;
			}
			presentTimer.pool->SetName("CS native present copy");
			presentTimer.stride = (std::max)(presentTimer.pool->GetQueryResultInfo().elementSize, 8u);
			const rhi::ResourceDesc bufferDesc = rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, presentTimer.stride * desc.count, rhi::HeapType::Readback, {}, "CS native present copy timestamps");
			if (Rhi().CreateCommittedResource(bufferDesc, presentTimer.readback) != rhi::Result::Ok || !presentTimer.readback) {
				logger::warn("[ORG native] the present copy has no GPU timer: the timestamp readback could not be made");
				presentTimer = {};
				return;
			}
			presentTimer.msPerTick = 1000.0 / static_cast<double>(ticksPerSecond);
			logger::info("[ORG native] the present copy is timed on the GPU (\"native present copy\" in the [GpuEvents] lines)");
		}

		void NativeState::BeginPresentTimer(rhi::CommandList& a_list, uint32_t a_slot)
		{
			if (!presentTimer.pool)
				return;
			a_list.ResetQueries(presentTimer.pool->GetHandle(), a_slot * 2, 2);
			a_list.WriteTimestamp(presentTimer.pool->GetHandle(), a_slot * 2, rhi::Stage::Top);
		}

		void NativeState::EndPresentTimer(rhi::CommandList& a_list, uint32_t a_slot)
		{
			if (!presentTimer.pool)
				return;
			a_list.WriteTimestamp(presentTimer.pool->GetHandle(), a_slot * 2 + 1, rhi::Stage::Bottom);
			a_list.ResolveQueryData(presentTimer.pool->GetHandle(), a_slot * 2, 2, presentTimer.readback->GetHandle(), presentTimer.stride * a_slot * 2);
		}

		void NativeState::ReadPresentTimer(uint32_t a_slot)
		{
			if (!presentTimer.pool || !std::exchange(presentTimer.pending[a_slot], false))
				return;
			void* mapped = nullptr;
			presentTimer.readback->Map(&mapped, presentTimer.stride * a_slot * 2, presentTimer.stride * 2);
			if (!mapped)
				return;
			uint64_t ticks[2]{};
			std::memcpy(&ticks[0], static_cast<const std::byte*>(mapped), sizeof(uint64_t));
			std::memcpy(&ticks[1], static_cast<const std::byte*>(mapped) + presentTimer.stride, sizeof(uint64_t));
			presentTimer.readback->Unmap(0, 0);
			if (!ticks[0] || ticks[1] < ticks[0])
				return;
			GpuTimingSource::Range range;
			range.name = "native present copy";
			range.queue = GpuTimingSource::Queue::Graphics;
			// A sub-range keeps it out of the queue's walk, so it adds a row and changes no other range's self time.
			range.kind = GpuTimingSource::RangeKind::Sub;
			range.beginTick = ticks[0];
			range.endTick = ticks[1];
			range.ms = static_cast<double>(ticks[1] - ticks[0]) * presentTimer.msPerTick;
			GpuTimingSource::AddExternalRange(std::move(range));
		}

		bool NativeState::SkipPresentCopy()
		{
#if defined(CS_RELEASE_PROFILE)
			return false;
#else
			static const bool skip = [] {
				const bool on = Switches::On("CS_ORG_PRESENT_COPY_SKIP");
				if (on)
					logger::warn("[ORG native] CS_ORG_PRESENT_COPY_SKIP=1: the present skips its copy; the screen shows garbage and timings stay valid");
				return on;
			}();
			return skip;
#endif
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
			if (!presentValue || presentTimeline->HostWait(presentValue) == rhi::Result::Ok)
				return;
			lost = true;
			logger::error("[ORG native] the presents' copies never finished on the GPU; nothing more is shown");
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
			ZoneScopedN("CS.Native.ResizeSwapchain");
			if (lost.load(std::memory_order_relaxed))
				return;
			// A minimized window's surface has no size: the resize waits for the restore, whose present recreates the swap chain.
			if (!WindowDrawable()) {
				swapBufferCount = a_count;
				resizeRequested = true;
				logger::info("[ORG native] the swap chain resize to {}x{} waits for the window to have a client area", a_width, a_height);
				return;
			}
			WaitPresents();
			if (lost.load(std::memory_order_relaxed))
				return;
			if (swapchain->ResizeBuffers(a_count, a_width, a_height, swapchainFormat, 0) != rhi::Result::Ok)
				RenderGraph::Fatal("native device", fmt::format("the swap chain could not be resized to {}x{} with {} images", a_width, a_height, a_count));
			swapBufferCount = a_count;
			swapWidth = a_width;
			swapHeight = a_height;
			// Vulkan makes the images at the surface's size, which can differ from the size asked for.
			swapchain->Extent(swapWidth, swapHeight);
			// The resize remade the images, so a mode change reported before it is served.
			resizeRequested = false;
			logger::info("[ORG native] swap chain resized to {}x{} on the submission thread", swapWidth, swapHeight);
		}

		bool NativeState::WindowDrawable() const
		{
			RECT client{};
			return !::IsIconic(window) && ::GetClientRect(window, &client) && client.right > client.left && client.bottom > client.top;
		}

		void NativeState::RecreateSwapchain()
		{
			uint32_t w = swapWidth, h = swapHeight;
			if (RECT client{}; ::GetClientRect(window, &client) && client.right > client.left && client.bottom > client.top) {
				w = static_cast<uint32_t>(client.right - client.left);
				h = static_cast<uint32_t>(client.bottom - client.top);
			}
			ResizeSwapchain(swapBufferCount, w, h);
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
			const bool hdr10 = swapchain->ColorSpace() == rhi::SwapchainColorSpace::Hdr10St2084;
			const bool layer = swapchain->Caps().presentationLayer;
			// HDR10's images are 10-bit, and the present copies kFRAMEBUFFER bit for bit: a kFRAMEBUFFER the surface made 8-bit has no HDR10.
			hdr10Supported.store(swapchain->IsColorSpaceSupported(rhi::SwapchainColorSpace::Hdr10St2084) && format == DXGI_FORMAT_R10G10B10A2_UNORM,
				std::memory_order_relaxed);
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
			if (lost.load(std::memory_order_relaxed))
				return;
			const auto start = std::chrono::steady_clock::now();
			WaitPresents();
			if (lost.load(std::memory_order_relaxed))
				return;
			// HDR10 the output cannot show presents SDR, and so does a kFRAMEBUFFER the surface made 8-bit: HDR10's images are 10-bit,
			// and the present copies bit for bit.
			const bool hdr = a_config.hdr && swapchain->IsColorSpaceSupported(rhi::SwapchainColorSpace::Hdr10St2084) &&
			                 format == DXGI_FORMAT_R10G10B10A2_UNORM;
			if (a_config.hdr && !hdr)
				logger::warn("[ORG native] HDR is on, but the display path does not take HDR10 (ST.2084, Rec. 2020){}. Presenting SDR.",
					format == DXGI_FORMAT_R10G10B10A2_UNORM ? "" : ", and kFRAMEBUFFER is not 10-bit");
			swapchain.Reset();
			// The step stored last, so a feature load change waiting for a replacement goes through whichever request runs.
			const auto tornDown = FrameGen::NativePresenter::Get().TornDown();
			if (tornDown && !tornDown())
				RenderGraph::Fatal("native device", fmt::format("the presentation's torn-down step failed for {}", describe()));
			rhi::SwapchainDesc desc{};
			desc.hwnd = window;
			desc.width = swapWidth;
			desc.height = swapHeight;
			desc.format = swapchainFormat;
			desc.bufferCount = swapBufferCount;
			desc.presentationLayer = a_config.method != FrameGen::Method::kNone;
			// A layer bakes the present mode in (FidelityFX's swap chain does), so make it with the mode the vsync asks for.
			// BasicRHI picks the first mode from allowTearing.
			desc.allowTearing = a_config.tearing && !(desc.presentationLayer && a_config.vsync);
			desc.colorSpace = hdr ? rhi::SwapchainColorSpace::Hdr10St2084 : rhi::SwapchainColorSpace::SrgbNonlinear;
			if (const auto created = Rhi().CreateSwapchain(desc, swapchain); created != rhi::Result::Ok || !swapchain)
				RenderGraph::Fatal("native device", fmt::format("the swap chain could not be made for {} (BasicRHI result {})", describe(), static_cast<int>(created)));
			if (!SetSwapchainLatency())
				RenderGraph::Fatal("native device", fmt::format("the new swap chain refused a frame latency of {}", frameLatency + 1));
			// A fresh swap chain has no mode change pending.
			resizeRequested = false;
			layerVsync = desc.presentationLayer ? std::optional<bool>(a_config.vsync) : std::nullopt;
			PublishPresentation(a_serial, a_config.vsync);
			FrameGen::NativePresenter::Get().Replaced(a_serial);
			logger::info("[ORG native] presentation replaced (request {}): {}; {} images {}x{}, presentation layer {}, {:.1f} ms", a_serial, describe(),
				swapchain->ImageCount(), swapWidth, swapHeight, desc.presentationLayer,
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
			return swapchain && swapchain->SetMaximumFrameLatency(frameLatency + 1) == rhi::Result::Ok;
		}

		void NativeState::PaceQueuedPresent(bool a_freeSlice)
		{
			// Pace before taking presentLock. The previous present holds it through its frame latency wait.
			const uint64_t queued = queuedPresents.load(std::memory_order_relaxed);
			// The submissions this waits for may wait for late recordings nobody took yet.
			RenderGraphRuntime::Get().HelpLateRecording();
			if (donePresents.load(std::memory_order_acquire) < queued) {
				// The wait's first part frees queued driver memory while the submission thread is still in the present's own waits. Once
				// it starts the present's copy, a free would delay that copy: the slice stops there.
				static const bool s_presentWait = !Switches::Off("CS_FREE_SLICE_PRESENT_WAIT");
				const bool slice = a_freeSlice && s_presentWait;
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
					for (auto done = donePresents.load(std::memory_order_acquire); done < queued; done = donePresents.load(std::memory_order_acquire))
						donePresents.wait(done, std::memory_order_acquire);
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
			const uint64_t queued = queuedPresents.load(std::memory_order_relaxed);
			PresentSource source;
			{
				std::lock_guard guard(presentLock);
				if (lost.load(std::memory_order_relaxed) || !backBuffer)
					return S_OK;
				// The version current now, since the render thread may adopt the next one before this present runs.
				source = CurrentSource();
				if (!source.graph)
					return S_OK;
			}
			queuedPresents.store(queued + 1, std::memory_order_relaxed);
			RenderGraphRuntime::Get().QueueOnSubmitThread([this, source = std::move(source), a_syncInterval, queued, waits = RenderGraphRuntime::Get().TakePresentWaits(),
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
					const uint64_t before = presentValue;
					// Reflex and DLSS-G read the present's frame from PresentStart: set here, where the frame presents.
					if (markerFrame)
						Streamline::GetSingleton()->SetPCLMarkerForFrame(Streamline::PclMarker::PresentStart, markerFrame);
					(void)PresentLocked(a_syncInterval, source);
					if (markerFrame)
						Streamline::GetSingleton()->SetPCLMarkerForFrame(Streamline::PclMarker::PresentEnd, markerFrame);
					presentTaskStats.Add(std::chrono::steady_clock::now() - start);
					LogPresentStats();
					pacedCopies[queued % kPacedPresents].store(presentValue != before ? presentValue : 0, std::memory_order_release);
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
			if (lost.load(std::memory_order_relaxed))
				return S_OK;  // already reported, and the game's frame still ends
			// A minimized window shows nothing. A pending recreate stays pending until the window has a client area again.
			if (!WindowDrawable())
				return S_OK;
			if (std::exchange(resizeRequested, false))
				RecreateSwapchain();
			if (!backBuffer || !a_source.graph)
				return S_OK;
			const uint32_t slot = static_cast<uint32_t>(presents % kPresentSlots);
			bool slotLost = false;
			if (slotValues[slot]) {
				ZoneScopedN("CS.Native.PresentSlotWait");
				slotLost = presentTimeline->HostWait(slotValues[slot]) != rhi::Result::Ok;
			}
			if (slotLost) {
				lost = true;
				logger::error("[ORG native] a present's copy never finished on the GPU; nothing more is shown");
				return S_OK;
			}
			ReadPresentTimer(slot);

			// D3D12 Present does not block for frame latency, so pace on the swap chain's waitable object. Vulkan's Present blocks itself.
			if (OnD3D12()) {
				const auto paced = swapchain->WaitForFrameLatency(1'000'000'000ull);
				if (paced != rhi::Result::Ok && paced != rhi::Result::Unsupported) {
					static std::atomic_flag logged;
					if (!logged.test_and_set())
						logger::warn("[ORG native] the swap chain's frame latency wait returned {} (logged once)", static_cast<int>(paced));
				}
			}
			const uint32_t index = swapchain->CurrentImageIndex();
			const rhi::ResourceHandle target = swapchain->Image(index);
			// The present's own waits are over: from here the submission thread records the copy and presents.
			LeaveWaiting();
			// The slot is the graph's, so the copy always goes through the ledger. A refusal has no other path.
			return PresentThroughLedger(*a_source.graph, a_source.graph, a_source.width, a_source.height, slot, target, a_syncInterval);
		}

		HRESULT NativeState::PresentThroughLedger(org::Resource& a_backBuffer, std::shared_ptr<const void> a_keepAlive, uint32_t a_width, uint32_t a_height,
			uint32_t a_slot, rhi::ResourceHandle a_target, UINT a_syncInterval)
		{
			const auto source = a_backBuffer.GetAPIResource().GetHandle();
			// A mode change can remake the swap chain alone, and a resize lands before kFRAMEBUFFER's version, so copy the smaller size.
			// Vulkan makes the images at the surface's size, which a window still being dragged has changed since the request, so the
			// images' own size bounds the copy.
			uint32_t imageWidth = swapWidth, imageHeight = swapHeight;
			swapchain->Extent(imageWidth, imageHeight);
			const uint32_t copyWidth = (std::min)(a_width, imageWidth), copyHeight = (std::min)(a_height, imageHeight);
			const std::array accesses{ ::RenderGraph::ExternalWork::CopySource(a_backBuffer) };
			const rhi::TimelinePoint signal{ presentTimeline->GetHandle(), presentValue + 1 };
			const bool submitted = ::RenderGraph::ExternalWork::Submit(
				"native present copy", accesses,
				[&](rhi::CommandList& a_list) {
					BeginPresentTimer(a_list, a_slot);
					rhi::TextureBarrier before{};
					before.texture = a_target;
					before.beforeSync = rhi::ResourceSyncState::None;
					before.afterSync = rhi::ResourceSyncState::Copy;
					before.beforeAccess = rhi::ResourceAccessType::None;
					before.afterAccess = rhi::ResourceAccessType::CopyDest;
					before.beforeLayout = rhi::ResourceLayout::Undefined;
					before.afterLayout = rhi::ResourceLayout::CopyDest;
					before.discard = true;
					a_list.Barriers({ { &before, 1 }, {}, {} });
					rhi::TextureCopyRegion to{};
					to.texture = a_target;
					to.width = copyWidth;
					to.height = copyHeight;
					rhi::TextureCopyRegion from{};
					from.texture = source;
					from.width = copyWidth;
					from.height = copyHeight;
					if (!SkipPresentCopy())
						a_list.CopyTextureRegion(to, from);
					EndPresentTimer(a_list, a_slot);
					rhi::TextureBarrier after = before;
					after.beforeSync = rhi::ResourceSyncState::Copy;
					after.afterSync = rhi::ResourceSyncState::None;
					after.beforeAccess = rhi::ResourceAccessType::CopyDest;
					after.afterAccess = rhi::ResourceAccessType::Present;
					after.beforeLayout = rhi::ResourceLayout::CopyDest;
					after.afterLayout = rhi::ResourceLayout::Present;
					after.discard = false;
					a_list.Barriers({ { &after, 1 }, {}, {} });
				},
				std::move(a_keepAlive), { &signal, 1 });
			// The client shut down at the window's close: nothing is shown any more.
			if (!submitted)
				return S_OK;
			slotValues[a_slot] = ++presentValue;
			presentTimer.pending[a_slot] = static_cast<bool>(presentTimer.pool);
			return FinishPresent(signal, a_syncInterval);
		}

		HRESULT NativeState::FinishPresent(const rhi::TimelinePoint& a_signal, UINT a_syncInterval)
		{
			// Diagnostic. Each present waits for the GPU, which tells a cross-frame memory reuse race from a GPU ordering bug.
			static const bool syncPresent = Switches::On("CS_ORG_NATIVE_SYNC_PRESENT");
			if (syncPresent)
				(void)Rhi().WaitIdle();
			++presents;
			if (presents % 600 == 0)
				::RenderGraph::RawAccess::Summary();

			rhi::PresentSyncDesc sync{};
			sync.queue = graphics;
			sync.wait = a_signal;
			// A presentation layer keeps the vsync it was made with. A change is a replacement (the frame generation controller asks
			// for it), never a recreate inside the present, which would skip the replacement's torn-down step.
			const bool vsync = layerVsync.value_or(a_syncInterval > 0);
			rhi::Result presented;
			{
				ZoneScopedN("CS.Native.SwapchainPresent");
				const auto start = std::chrono::steady_clock::now();
				presented = swapchain->Present(vsync, sync);
				presentCallStats.Add(std::chrono::steady_clock::now() - start);
			}
			// CS_SUBMIT_TRACE: the submissions since the last present, then this present's marker.
			RenderGraph::SubmitTraceFile::Drain();
			// The overlay's present interval and the submission thread's CPU time (FrameTiming).
			FrameTiming::RegisterThread(FrameTiming::Thread::Submit);
			FrameTiming::OnPresented();
			if (presents == 1)
				Stage("first present", fmt::format("{}x{}, result {}", width, height, static_cast<int>(presented)));
			// BasicRHI only queues validation messages. They reach the log when drained.
			if (validation)
				Rhi().CheckDebugMessages();
			if (presented == rhi::Result::ModeChanged) {
				resizeRequested = true;
			} else if (presented != rhi::Result::Ok) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::error("[ORG native] Present failed ({})", static_cast<int>(presented));
				if (presented == rhi::Result::DeviceLost || presented == rhi::Result::DeviceRemoved || presented == rhi::Result::DeviceHung)
					lost = true;
				else
					resizeRequested = true;
			}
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
