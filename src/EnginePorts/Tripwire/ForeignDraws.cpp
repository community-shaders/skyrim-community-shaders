#include "EnginePorts/Tripwire/ForeignDraws.h"

#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/ForeignDraws/EngineMirrors.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideDevice.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideMemory.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideObjects.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

#include "Snapshot/Publication.h"
#include "Utils/CodeAddress.h"
#include "Utils/D3D.h"
#include "Utils/Switches.h"
#include <imgui.h>
#include <rhi_helpers.h>

#include <DirectXTex.h>
#include <d3d11_4.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace RenderGraph::Engine::Tripwire::ForeignDraws
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		/** @brief A picture that wasn't drawn again for this long goes, and its textures with it: its thread or its menu stopped drawing. */
		constexpr auto kStalePicture = std::chrono::seconds(1);

		/** @brief A thread's queue that holds more than this runs without a present. Only a game that updates without rendering for a long time gets there. */
		constexpr std::size_t kMaxQueuedBytes = 256u << 20;
		/** @brief An open list that holds more than this runs at the next call, not only when the frame ends. */
		constexpr std::size_t kMaxOpenBytes = 32u << 20;
		constexpr std::size_t kCallBytes = 256;  // what a recorded call is counted as

		/** @brief What a thread's draws on the engine's targets go to. A resize makes a new one. */
		struct Overlay
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11RenderTargetView> rtv;
			UINT width = 0, height = 0;
		};

		/** @brief Slot::written of a texture whose copy is being recorded. */
		constexpr std::uint64_t kWriting = ~0ull;

		/** @brief A copy of an overlay. The side device writes it, CS's ImGui pass or a menu's display reads it. */
		struct Slot
		{
			std::shared_ptr<SideDevice::RingTexture> backing;  // the descriptor keeps it alive until the GPU is done with it
			winrt::com_ptr<ID3D11ShaderResourceView> view;     // names it to CS's UI (ResolvePicture)
			org::OwnedDescriptorBinding binding;               // made by the frame that reads it first
			std::uint64_t written = 0;                         // Backend::Finished reaches this once the copy is done
			std::uint64_t readFrame = 0;                       // the last frame that reads it
			bool shown = false;
			UINT width = 0, height = 0;
		};

		/**
		 * @brief The pictures of one stream of draws. The newest finished one is shown until a newer one is, or until the plugin stops drawing.
		 * There are as many textures as frames read or write at once, usually three.
		 */
		struct Ring
		{
			Ring(const char* a_name = "UiLayer") :
				name(a_name) {}

			const char* const name;
			std::mutex lock;
			std::vector<Slot> slots;
			std::uint64_t newest = 0;  // Slot::written of the last picture
			bool ended = false;        // the plugin's last frame drew nothing. The last picture is still shown once
			Clock::time_point drawn{};
		};

		/** @brief Under the ring's lock: the picture to show, or null. */
		Slot* ShownSlot(Ring& a_ring, std::uint64_t a_finished)
		{
			Slot* shown = nullptr;
			for (auto& slot : a_ring.slots)
				if (slot.view && slot.written && slot.written <= a_finished && (!shown || slot.written > shown->written))
					shown = &slot;
			return shown && a_ring.ended && shown->shown && shown->written == a_ring.newest ? nullptr : shown;
		}

		/** @brief Under the ring's lock: the slot for a new picture. No frame reads it. */
		std::size_t FreeSlot(Ring& a_ring, std::uint64_t a_finished)
		{
			const auto completed = ::RenderGraph::FrameClock::GpuCompleted();
			const auto* const shown = ShownSlot(a_ring, a_finished);
			std::size_t last = 0, writing = 0;
			for (std::size_t i = 0; i < a_ring.slots.size(); ++i) {
				const auto& slot = a_ring.slots[i];
				if (slot.written > a_finished) {
					if (!writing++ || slot.written > a_ring.slots[last].written)
						last = i;
				} else if (&slot != shown && completed >= slot.readFrame)
					return i;
			}
			// The new picture replaces one nobody saw yet. The one before that stays, or none would finish while new ones keep coming.
			if (writing > 1)
				return last;
			a_ring.slots.emplace_back();
			return a_ring.slots.size() - 1;
		}

		/** @brief A texture both devices use. Its view is null when it can't be made. */
		Slot MakeSlot(SideDevice::Backend& a_side, const std::string& a_name, UINT a_width, UINT a_height)
		{
			Slot slot;
			slot.backing = a_side.MakeRingTexture(a_name.c_str(), a_width, a_height);
			if (!slot.backing || FAILED(a_side.device->CreateShaderResourceView(slot.backing->texture.get(), nullptr, slot.view.put()))) {
				static std::once_flag s_logged;
				std::call_once(s_logged, [&] {
					logger::warn("[ORG] foreign draws: native texture {} ({}x{}) could not be made, so a plugin's draws are missing until one can", a_name, a_width, a_height);
				});
				return {};
			}
			Util::SetResourceName(slot.view.get(), (a_name + " SRV").c_str());
			slot.width = a_width;
			slot.height = a_height;
			return slot;
		}

		/** @brief Under a ContextLock: copies a_overlay into a_ring, which shows it once the GPU has made it. */
		void Publish(SideDevice::Backend& a_side, Ring& a_ring, const Overlay& a_overlay)
		{
			Slot slot, old;  // old's texture goes after the lock
			std::size_t index = 0;
			{
				std::scoped_lock lock(a_ring.lock);
				index = FreeSlot(a_ring, a_side.Finished());
				slot = a_ring.slots[index];
				a_ring.slots[index].written = kWriting;
				a_ring.drawn = Clock::now();
			}
			if (!slot.view || slot.width != a_overlay.width || slot.height != a_overlay.height)
				slot = MakeSlot(a_side, fmt::format("ForeignDraws::{}{}", a_ring.name, index), a_overlay.width, a_overlay.height);
			slot.written = 0;
			slot.shown = false;
			if (slot.view) {
				a_side.BeginUse(*slot.backing);
				a_side.immediate->CopyResource(slot.backing->texture.get(), a_overlay.texture.get());
				a_side.EndUse(*slot.backing);
				slot.written = a_side.Signal();
			}
			std::scoped_lock lock(a_ring.lock);
			if (slot.written) {
				a_ring.newest = slot.written;
				a_ring.ended = false;
			}
			old = std::exchange(a_ring.slots[index], std::move(slot));
		}

		void EndPictures(Ring& a_ring)
		{
			std::scoped_lock lock(a_ring.lock);
			a_ring.ended = true;
		}

		/** @brief At the present: a ring that wasn't drawn into for kStalePicture gives its textures back. True when it has none. */
		bool DropStale(Ring& a_ring, std::uint64_t a_finished)
		{
			std::vector<Slot> old;  // released after the lock
			std::scoped_lock lock(a_ring.lock);
			if (a_ring.slots.empty() || Clock::now() - a_ring.drawn <= kStalePicture)
				return a_ring.slots.empty();
			const auto completed = ::RenderGraph::FrameClock::GpuCompleted();
			bool used = false;
			for (auto& slot : a_ring.slots) {
				if (slot.written > a_finished)
					used = true;
				else {
					slot.written = 0;  // not shown any more
					used |= completed < slot.readFrame;
				}
			}
			if (!used)
				old.swap(a_ring.slots);
			return !used;
		}

		/** @brief Under the ring's lock, render owner: the frame being recorded reads a_slot, or at the present the next one's ImGui pass. */
		void ReadSlot(Slot& a_slot)
		{
			a_slot.shown = true;
			a_slot.readFrame = (std::max)(a_slot.readFrame, ::RenderGraph::FrameClock::BeginFrame() + 1);
			if (a_slot.binding)
				return;
			rhi::SrvDesc srv{};
			srv.dimension = rhi::SrvDim::Texture2D;
			srv.formatOverride = rhi::helpers::ToRHI(DXGI_FORMAT_R8G8B8A8_UNORM);
			srv.tex2D.mostDetailedMip = 0;
			srv.tex2D.mipLevels = 1;
			a_slot.binding = ShaderBindings::CreateShaderResourceView(a_slot.backing->image.Get(), a_slot.backing, srv);
		}

		/** @brief A finished list and what comes with it. It runs exactly once. */
		struct Piece
		{
			winrt::com_ptr<ID3D11CommandList> list;  // null when only the picture is left to show
			std::vector<EngineMirrors::MirrorPtr> mirrors;
			std::vector<ID3D11Resource*> writes;
			std::shared_ptr<const Overlay> overlay;  // when clears or shows is set
			bool clears = false;                     // its draws on the overlay are the picture's first
			Ring* shows = nullptr;                   // the overlay holds a whole picture after it, which goes there
			std::size_t bytes = 0;
			std::uint64_t order = 0;  // its place in all queues
		};

		/**
		 * @brief One recording thread: its deferred context, overlay and pictures.
		 *
		 * Calls go into one open list. RunList ends it and starts the next with its binds. The thread's boundary clears them.
		 */
		struct ThreadRecord
		{
			// The owning thread only.
			winrt::com_ptr<ID3D11DeviceContext> context;
			bool touched = false;                                // the context may not have the state a frame starts with
			bool work = false;                                   // the open list holds more than binds
			bool framed = false;                                 // the thread reaches frame boundaries (EndThreadFrame)
			bool ran = false;                                    // lists ran since the last Flush
			bool poisoned = false;                               // PoisonList: the list doesn't run, and the boundary drops it
			std::vector<std::pair<ID3D11Resource*, UINT>> maps;  // open on the deferred context
			std::string firstCaller;
			winrt::com_ptr<ID3D11BlendState> blend;  // as the plugin bound it (ApplyBlend)
			std::array<float, 4> blendFactor{ 1.0f, 1.0f, 1.0f, 1.0f };
			UINT sampleMask = 0xffffffffu;
			bool onOverlay = true;       // render target 0 is the overlay
			bool overlayTarget = true;   // one of the targets is the overlay
			bool overlayUnbound = true;  // the overlay is the target, but isn't made and bound before something needs it (BindOverlay)
			std::shared_ptr<const Overlay> overlay;
			bool drawn = false;     // the overlay holds draws that no ring has, run or not
			bool clears = false;    // the first of them is in the open list
			bool setAside = false;  // before has a picture of this frame
			std::size_t bytes = 0;
			std::vector<EngineMirrors::MirrorPtr> mirrors;  // engine textures read since the boundary
			std::vector<ID3D11Resource*> writes;            // what was written since the boundary (WatchSideTexture)

			// Any thread.
			Ring before{ "OverlayBefore" };  // what the thread drew before a UI scope, drawn under top
			Ring top{ "Overlay" };
			std::atomic<std::uint32_t> queued{ 0 };  // queue's size
			std::atomic<bool> ended{ false };        // its thread exited

			// Under a ContextLock.
			std::vector<Piece> queue;  // for the next present: a list that reads an engine texture, and those after it
		};

		struct State
		{
			std::mutex lock;
			std::vector<std::shared_ptr<ThreadRecord>> threads;

			// Under a ContextLock.
			std::uint64_t order = 0;              // the last queued piece's
			std::vector<ID3D11Resource*> mapped;  // open maps on the side immediate context, one entry each, only compared
		};

		State& GetState()
		{
			static State state;
			return state;
		}

		std::array<Ring, kMaxUiLayers>& LayerRings()
		{
			static std::array<Ring, kMaxUiLayers> s_rings;
			return s_rings;
		}

		/** @brief The calling thread's UI scope. */
		struct UiScope
		{
			int depth = 0;
			int cut = 0;        // layers cut so far
			bool drew = false;  // draws on the overlay since the scope's start or the last cut
		};

		thread_local std::shared_ptr<ThreadRecord> t_record;
		thread_local const void* t_outerCaller = nullptr;
		thread_local UiScope t_uiScope;
		thread_local PictureScope* t_picture = nullptr;

		/** @brief The D3D11 device for other plugins, made on first use. Null when it cannot be made. Any thread. */
		SideDevice::Backend* Side()
		{
			static const std::unique_ptr<SideDevice::Backend> s_side = [] {
				auto side = ::RenderGraph::Backend::IsD3D12() ? SideDevice::MakeD3D12() : SideDevice::MakeVulkan();
				if (side && !side->MakeFence()) {
					logger::warn("[ORG] foreign draws: the side device has no fence to tell when a picture is done; other plugins' overlays are not shown");
					side = nullptr;
				}
				// Plugins' copies and updates reach the immediate context from their own threads, and the present uses it too.
				if (winrt::com_ptr<ID3D10Multithread> multithread; side && SUCCEEDED(side->immediate->QueryInterface(IID_PPV_ARGS(multithread.put()))))
					multithread->SetMultithreadProtected(TRUE);
				return side;
			}();
			return s_side.get();
		}

		ID3D11Device* SideDeviceOrNull()
		{
			const auto* side = Side();
			return side ? side->device.get() : nullptr;
		}

		ID3D11DeviceContext* SideImmediateOrNull()
		{
			const auto* side = Side();
			return side ? side->immediate.get() : nullptr;
		}

		bool Enabled()
		{
			// Settled once the engine's handles or the native device exist. No foreign call reaches a handle before that.
			static std::atomic<int> s_enabled{ -1 };
			const int known = s_enabled.load(std::memory_order_acquire);
			if (known >= 0)
				return known == 1;
			if (!EngineDevice() && !Native::Active())
				return false;
			const bool on = !Switches::Off("CS_FOREIGN_DRAWS") && Side();
			s_enabled.store(on ? 1 : 0, std::memory_order_release);
			logger::info("[ORG] foreign draws: {}", on ? "other plugins' draws on the engine's context go to a D3D11 device of their own and are drawn over the frame" :
														 "off; other plugins' draws on the engine's context are dropped");
			return on;
		}

		/** @brief Null when it fails. a_mayPass then tells whether a later try may work. */
		winrt::com_ptr<ID3D11Texture2D> MakeStaging(SideDevice::Backend& a_side, const D3D11_TEXTURE2D_DESC& a_desc, bool& a_mayPass)
		{
			D3D11_TEXTURE2D_DESC desc = a_desc;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.MiscFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> staging;
			if (FAILED(a_side.device->CreateTexture2D(&desc, nullptr, staging.put()))) {
				// DXVK gives a lack of memory the error of a bad description. Without an output D3D11 only checks the description.
				a_mayPass = a_side.device->CreateTexture2D(&desc, nullptr, nullptr) == S_FALSE && SUCCEEDED(a_side.device->GetDeviceRemovedReason());
				return nullptr;
			}
			Util::SetResourceName(staging.get(), "ForeignDraws::SideTextureReadback");
			return staging;
		}

		struct SideWatch
		{
			std::uint64_t token = 0;
			winrt::com_ptr<ID3D11Texture2D> texture;
			D3D11_TEXTURE2D_DESC desc{};
			SideMappedCallback onMapped;
			winrt::com_ptr<ID3D11Texture2D> staging;
			bool dirty = false;                           // written since its last copy into staging
			bool reading = false;                         // the copy into staging isn't mapped yet
			std::shared_ptr<SideTextureMapping> mapping;  // staging is mapped until its reader is done
			bool fresh = false;                           // not copied yet: lists recorded before the watch may still write it
			bool making = false, unmade = false;          // staging is being made on a worker, or can never be made
			bool loggedBusy = false, loggedUnmade = false;
			std::chrono::steady_clock::time_point mapped;
			float submitMs = 0, mapMs = 0;  // for the log
			bool submitted = false;
		};

		/** @brief A mapped staging texture whose watch ended before its reader was done. */
		struct EndedMapping
		{
			winrt::com_ptr<ID3D11Texture2D> staging;
			std::shared_ptr<SideTextureMapping> mapping;
		};

		struct SideWatches
		{
			// Callbacks run under it, so after UnwatchSideTexture none of that watch runs any more.
			std::mutex lock;
			std::vector<SideWatch> watches;
			std::vector<EndedMapping> ended;
			std::atomic<std::uint32_t> count{ 0 };  // of both

			void Count() { count.store(static_cast<std::uint32_t>(watches.size() + ended.size()), std::memory_order_release); }
			std::uint64_t next = 1;
		};

		SideWatches& Watches()
		{
			// Never destroyed: a worker may still read a mapped texture while the process ends.
			static auto* s_watches = new SideWatches;
			return *s_watches;
		}

		/** @brief Notes a write in this thread's open list, watched or not: a watch may start before the list runs. The address is only compared. */
		void NoteListWriteOf(ID3D11Resource* a_resource)
		{
			if (!a_resource || !t_record)
				return;
			if (std::ranges::find(t_record->writes, a_resource) == t_record->writes.end())
				t_record->writes.push_back(a_resource);
		}

		float Milliseconds(std::chrono::steady_clock::time_point a_since)
		{
			return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - a_since).count();
		}

		/** @brief On a worker: the render thread doesn't wait for that much memory. */
		void MakeStagingLater(std::uint64_t a_token, const D3D11_TEXTURE2D_DESC& a_desc)
		{
			(void)::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Preparation, "side texture staging", [a_token, a_desc] {
				auto* side = Side();
				bool mayPass = false;
				auto staging = side ? MakeStaging(*side, a_desc, mayPass) : nullptr;
				auto& watches = Watches();
				std::scoped_lock lock(watches.lock);
				const auto watch = std::ranges::find(watches.watches, a_token, &SideWatch::token);
				if (watch == watches.watches.end())
					return;
				watch->making = false;
				watch->unmade = !staging && !mayPass;
				if (!staging && !std::exchange(watch->loggedUnmade, true))
					logger::warn("[ORG] foreign draws: a side texture ({}x{}, format {}) could not be read: no staging texture; {}", a_desc.Width, a_desc.Height,
						static_cast<int>(a_desc.Format), mayPass ? "it is tried again at each present until there is memory" : "it is given up");
				watch->staging = std::move(staging);
			});
		}

		void Unmap(ID3D11DeviceContext* a_immediate, ID3D11Texture2D* a_staging, std::size_t a_levels)
		{
			for (std::size_t level = 0; level < a_levels; ++level)
				a_immediate->Unmap(a_staging, static_cast<UINT>(level));
		}

		/** @brief Maps every level of every slice without waiting. Null when that fails, or while the GPU has not finished the copy or there is no memory (a_later). */
		std::shared_ptr<SideTextureMapping> MapStaging(ID3D11DeviceContext* a_immediate, ID3D11Texture2D* a_staging, const D3D11_TEXTURE2D_DESC& a_desc, bool& a_later)
		{
			a_later = false;
			auto mapping = std::make_shared<SideTextureMapping>();
			mapping->desc = a_desc;
			for (UINT level = 0; level < a_desc.MipLevels * a_desc.ArraySize; ++level) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				const HRESULT hr = a_immediate->Map(a_staging, level, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
				if (FAILED(hr) || !mapped.pData) {
					a_later = hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == E_OUTOFMEMORY;
					Unmap(a_immediate, a_staging, SUCCEEDED(hr) ? level + 1 : level);
					if (!a_later)
						logger::warn("[ORG] foreign draws: a side texture ({}x{}, format {}) could not be read: map failed", a_desc.Width, a_desc.Height,
							static_cast<int>(a_desc.Format));
					return nullptr;
				}
				mapping->levels.push_back({ mapped.pData, mapped.RowPitch, mapped.DepthPitch });
			}
			return mapping;
		}

		/** @brief One step of a watch: copy, map, read or unmap. One copy is in flight at a time. True when a copy was recorded. */
		bool RefreshWatch(ID3D11DeviceContext* a_immediate, SideWatch& a_watch)
		{
			const auto start = std::chrono::steady_clock::now();
			if (a_watch.mapping) {
				if (a_watch.dirty && !std::exchange(a_watch.loggedBusy, true))
					logger::info(
						"[ORG] foreign draws: a plugin writes a texture CS copies ({}x{}, {:.1f} MB) again before its last contents were read; "
						"the newest contents follow after that (logged once per texture)",
						a_watch.desc.Width, a_watch.desc.Height, a_watch.mapping->Bytes() / (1024.0 * 1024.0));
				if (!a_watch.mapping->read.load(std::memory_order_acquire))
					return false;
				// Newer contents are copied instead.
				if (std::exchange(a_watch.mapping->again, false) && !a_watch.dirty) {
					a_watch.mapping->read.store(false, std::memory_order_relaxed);
					a_watch.onMapped(a_watch.mapping);
					return false;
				}
				const float readMs = std::chrono::duration<float, std::milli>(start - a_watch.mapped).count();
				Unmap(a_immediate, a_watch.staging.get(), a_watch.mapping->levels.size());
				a_watch.mapping = nullptr;
				static std::atomic<std::uint32_t> s_logged{ 0 };
				if (s_logged.fetch_add(1, std::memory_order_relaxed) < 16)
					logger::info("[ORG] foreign draws: read a side texture ({}x{}); render thread: submit {:.3f} ms, map {:.3f} ms, unmap {:.3f} ms; mapped for {:.1f} ms",
						a_watch.desc.Width, a_watch.desc.Height, a_watch.submitMs, a_watch.mapMs, Milliseconds(start), readMs);
				if (!a_watch.dirty)
					// Freed on a worker, as it was made.
					(void)::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Preparation, "side texture staging", [staging = std::move(a_watch.staging)] {});
			}
			if (a_watch.reading) {
				bool later = false;
				auto mapping = MapStaging(a_immediate, a_watch.staging.get(), a_watch.desc, later);
				if (later)
					return false;
				a_watch.reading = false;
				a_watch.mapMs = Milliseconds(start);
				a_watch.mapped = std::chrono::steady_clock::now();
				a_watch.mapping = mapping;
				a_watch.onMapped(std::move(mapping));
				if (a_watch.mapping)
					return false;
			}
			if (!a_watch.dirty || a_watch.fresh || a_watch.making)
				return false;
			if (!a_watch.staging) {
				if (std::exchange(a_watch.unmade, false)) {
					a_watch.dirty = false;
					a_watch.onMapped(nullptr);
				} else {
					a_watch.making = true;
					MakeStagingLater(a_watch.token, a_watch.desc);
				}
				return false;
			}
			const auto submit = std::chrono::steady_clock::now();
			a_immediate->CopyResource(a_watch.staging.get(), a_watch.texture.get());
			a_watch.submitMs = Milliseconds(submit);
			a_watch.submitted = true;
			a_watch.dirty = false;
			a_watch.reading = true;
			return true;
		}

		/** @brief At the present, render thread: hands out finished copies, then copies the textures written since. */
		void RefreshSideWatches()
		{
			auto& watches = Watches();
			if (watches.count.load(std::memory_order_acquire) == 0)
				return;
			auto* side = Side();
			if (!side)
				return;
			// A plugin's thread may be using the context, so its lock is taken only for something to do.
			if (std::scoped_lock lock(watches.lock); watches.ended.empty() &&
													 std::ranges::none_of(watches.watches, [](const SideWatch& a_watch) { return (a_watch.dirty && !a_watch.fresh) || a_watch.reading || (a_watch.mapping && a_watch.mapping->read.load(std::memory_order_acquire)); }))
				return;
			auto* immediate = side->immediate.get();
			const SideDevice::ContextLock context(*side);
			std::scoped_lock lock(watches.lock);
			bool copied = false;
			if (std::erase_if(watches.ended, [&](const EndedMapping& a_ended) {
					if (!a_ended.mapping->read.load(std::memory_order_acquire))
						return false;
					Unmap(immediate, a_ended.staging.get(), a_ended.mapping->levels.size());
					return true;
				}))
				watches.Count();
			for (auto& watch : watches.watches)
				copied |= RefreshWatch(immediate, watch);
			if (copied) {
				const auto start = std::chrono::steady_clock::now();
				immediate->Flush();
				const float ms = Milliseconds(start);
				for (auto& watch : watches.watches)
					if (std::exchange(watch.submitted, false))
						watch.submitMs += ms;
			}
		}

		/** @brief Under a ContextLock: whether a list that waits for the next present writes a_resource. */
		bool QueuedWrite(ID3D11Resource* a_resource)
		{
			auto& state = GetState();
			std::scoped_lock lock(state.lock);
			return std::ranges::any_of(state.threads, [&](const auto& a_thread) {
				return std::ranges::any_of(a_thread->queue, [&](const Piece& a_piece) { return std::ranges::find(a_piece.writes, a_resource) != a_piece.writes.end(); });
			});
		}

		/** @brief After the present's lists ran. A new watch whose texture a list still waiting writes stays fresh until that one ran too. */
		void BeginFreshWatches(SideDevice::Backend& a_side)
		{
			auto& watches = Watches();
			if (watches.count.load(std::memory_order_acquire) == 0)
				return;
			if (std::scoped_lock lock(watches.lock); std::ranges::none_of(watches.watches, &SideWatch::fresh))
				return;
			const SideDevice::ContextLock context(a_side);
			std::scoped_lock lock(watches.lock);
			for (auto& watch : watches.watches)
				if (watch.fresh && !QueuedWrite(watch.texture.get())) {
					watch.fresh = false;
					watch.dirty = true;
				}
		}

		// Tags every overlay texture. A plugin may keep its own view of one that a resize replaced (IsOverlay).
		constexpr GUID kOverlayTag{ 0x6d0c6f1b, 0x3a55, 0x4d0e, { 0x9b, 0x1e, 0x52, 0x7a, 0x0f, 0x8c, 0x41, 0xd3 } };

		D3D11_VIEWPORT SwapChainViewport()
		{
			DXGI_SWAP_CHAIN_DESC desc{};
			if (globals::d3d::swapChain)
				(void)globals::d3d::swapChain->GetDesc(&desc);
			return { 0.0f, 0.0f, static_cast<float>(desc.BufferDesc.Width), static_cast<float>(desc.BufferDesc.Height), 0.0f, 1.0f };
		}

		/** @brief The thread's overlay at the swap chain's size, or null. After a resize, what the frame drew before is not shown. */
		ID3D11RenderTargetView* OverlayTarget(ThreadRecord& a_record)
		{
			const auto viewport = SwapChainViewport();
			const UINT width = static_cast<UINT>(viewport.Width), height = static_cast<UINT>(viewport.Height);
			const auto current = [&] { return a_record.overlay ? a_record.overlay->rtv.get() : nullptr; };
			if (!width || !height || (a_record.overlay && a_record.overlay->width == width && a_record.overlay->height == height))
				return current();
			const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
			auto made = std::make_shared<Overlay>();
			const std::uint32_t tag = 1;
			if (FAILED(SideDeviceOrNull()->CreateTexture2D(&desc, nullptr, made->texture.put())) ||
				FAILED(SideDeviceOrNull()->CreateRenderTargetView(made->texture.get(), nullptr, made->rtv.put())) ||
				FAILED(made->texture->SetPrivateData(kOverlayTag, sizeof(tag), &tag))) {
				logger::warn("[ORG] foreign draws: the {}x{} overlay target could not be made", width, height);
				return current();
			}
			Util::SetResourceName(made->texture.get(), "ForeignDraws::OverlayTarget");
			SideMemory::NoteOwn(SideDevice::kOwnTextures, made->texture.get());
			Util::SetResourceName(made->rtv.get(), "ForeignDraws::OverlayTarget RTV");
			// Plugins get the texture as the back buffer and the view as the bound target.
			AdoptSideObject(made->texture.get());
			AdoptSideObject(made->rtv.get());
			made->width = width;
			made->height = height;
			a_record.overlay = std::move(made);
			a_record.clears = a_record.drawn;
			logger::info("[ORG] foreign draws: overlay target {}x{} for thread {}", width, height, ::GetCurrentThreadId());
			return current();
		}

		/** @brief Binds the overlay if it is the target and isn't bound yet. A thread that only touches the context never makes one. */
		void BindOverlay(ThreadRecord& a_record)
		{
			if (!std::exchange(a_record.overlayUnbound, false))
				return;
			ID3D11RenderTargetView* const view = OverlayTarget(a_record);
			a_record.context->OMSetRenderTargets(1, &view, nullptr);
		}

		/**
		 * @brief a_blend with coverage in its alpha, which plugins write anything to, since a back buffer's is never read. Immersive Equipment
		 * Displays' ImGui writes a * (1 - a), an alpha of zero for an opaque window.
		 */
		winrt::com_ptr<ID3D11BlendState> WithCoverage(const winrt::com_ptr<ID3D11BlendState>& a_blend)
		{
			if (!a_blend)
				return a_blend;
			static std::mutex s_lock;
			static std::vector<std::pair<winrt::com_ptr<ID3D11BlendState>, winrt::com_ptr<ID3D11BlendState>>> s_made;  // few: D3D11 shares equal states
			std::lock_guard guard(s_lock);
			for (const auto& [given, made] : s_made)
				if (given == a_blend)
					return made;
			D3D11_BLEND_DESC desc{};
			a_blend->GetDesc(&desc);
			auto& target = desc.RenderTarget[0];
			const bool layers = target.BlendEnable && target.DestBlend == D3D11_BLEND_INV_SRC_ALPHA && target.BlendOp == D3D11_BLEND_OP_ADD;
			const bool covers = (target.RenderTargetWriteMask & D3D11_COLOR_WRITE_ENABLE_ALPHA) && target.SrcBlendAlpha == D3D11_BLEND_ONE &&
			                    target.DestBlendAlpha == D3D11_BLEND_INV_SRC_ALPHA && target.BlendOpAlpha == D3D11_BLEND_OP_ADD;
			auto made = a_blend;
			if (layers && !covers) {
				target.SrcBlendAlpha = D3D11_BLEND_ONE;
				target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
				target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
				target.RenderTargetWriteMask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
				winrt::com_ptr<ID3D11BlendState> state;
				if (SUCCEEDED(SideDeviceOrNull()->CreateBlendState(&desc, state.put())))
					made = std::move(state);
			}
			s_made.emplace_back(a_blend, made);
			return made;
		}

		/** @brief Plugins bind the blend and the targets in either order. */
		void ApplyBlend(ID3D11DeviceContext* a_context, const ThreadRecord& a_record)
		{
			a_context->OMSetBlendState((a_record.onOverlay ? WithCoverage(a_record.blend) : a_record.blend).get(), a_record.blendFactor.data(), a_record.sampleMask);
		}

		/** @brief The context has D3D11's default state now. a_overlay: draws go to the overlay until the plugin binds a target. */
		void ResetState(ThreadRecord& a_record, bool a_overlay)
		{
			a_record.blend = nullptr;
			a_record.blendFactor.fill(1.0f);
			a_record.sampleMask = 0xffffffffu;
			a_record.onOverlay = a_record.overlayTarget = a_record.overlayUnbound = a_overlay;
		}

		/** @brief After ClearState: the state a frame starts with. */
		void StartState(ThreadRecord& a_record)
		{
			const auto viewport = SwapChainViewport();
			a_record.context->RSSetViewports(1, &viewport);
			ResetState(a_record, true);
		}

		/** @brief Runs a_piece on the side immediate context, with its mirrors as they are. */
		void RunPiece(SideDevice::Backend& a_side, const Piece& a_piece)
		{
			const SideDevice::ContextLock context(a_side);
			if (a_piece.clears) {
				static constexpr FLOAT kClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				a_side.immediate->ClearRenderTargetView(a_piece.overlay->rtv.get(), kClear);
			}
			if (a_piece.list) {
				EngineMirrors::BeginUse(a_side, a_piece.mirrors);
				a_side.immediate->ExecuteCommandList(a_piece.list.get(), FALSE);
				EngineMirrors::EndUse(a_side, a_piece.mirrors);
			}
			for (auto* written : a_piece.writes)
				NoteSideWrite(written);
			if (a_piece.shows)
				Publish(a_side, *a_piece.shows, *a_piece.overlay);
		}

		/**
		 * @brief Under a ContextLock: runs a_record's waiting lists up to order a_last. A list that writes what a plugin has mapped waits for the
		 * unmap, and so do those after it, since D3D11 forbids such a write.
		 */
		void RunQueue(SideDevice::Backend& a_side, ThreadRecord& a_record, std::uint64_t a_last)
		{
			auto& queue = a_record.queue;
			const auto& mapped = GetState().mapped;
			const auto end = std::ranges::find_if(queue, [&](const Piece& a_piece) {
				return a_piece.order > a_last || std::ranges::find_first_of(a_piece.writes, mapped) != a_piece.writes.end();
			});
			std::for_each(queue.begin(), end, [&](const Piece& a_piece) { RunPiece(a_side, a_piece); });
			queue.erase(queue.begin(), end);
			a_record.queued.store(static_cast<std::uint32_t>(queue.size()), std::memory_order_release);
		}

		/** @brief Runs a_piece now, or at the next present if it reads an engine texture or follows a piece that does. */
		void RunInOrder(ThreadRecord& a_record, Piece&& a_piece)
		{
			auto& side = *Side();
			const SideDevice::ContextLock context(side);
			auto& queue = a_record.queue;
			if (a_piece.mirrors.empty() && queue.empty()) {
				RunPiece(side, a_piece);
				a_record.ran = true;
				return;
			}
			a_piece.order = ++GetState().order;
			queue.push_back(std::move(a_piece));
			std::size_t bytes = 0;
			for (const auto& piece : queue)
				bytes += piece.bytes;
			a_record.queued.store(static_cast<std::uint32_t>(queue.size()), std::memory_order_release);
			if (bytes > kMaxQueuedBytes) {
				static std::once_flag s_logged;
				std::call_once(s_logged, [&] {
					logger::warn("[ORG] foreign draws: no frame was rendered for so long that {}'s waiting D3D11 work is over {} MB; it runs with older contents of the engine's textures",
						a_record.firstCaller, kMaxQueuedBytes >> 20);
				});
				RunQueue(side, a_record, GetState().order);
				a_record.ran = true;
			}
		}

		/**
		 * @brief Ends the open list and runs it (RunInOrder). The next one starts with its binds. a_shows: the overlay then holds a whole picture,
		 * which goes there. False when the list has to stay open: a map is open, or it is poisoned. The owning thread, or any once that exited.
		 */
		bool RunList(ThreadRecord& a_record, Ring* a_shows = nullptr)
		{
			if (!a_record.maps.empty() || a_record.poisoned)
				return false;
			Piece piece;
			if (std::exchange(a_record.work, false) && FAILED(a_record.context->FinishCommandList(TRUE, piece.list.put())))
				piece.list = nullptr;
			piece.bytes = std::exchange(a_record.bytes, 0);
			piece.clears = std::exchange(a_record.clears, false);
			piece.shows = a_shows;
			if (a_shows)
				a_record.drawn = false;
			if (piece.clears || piece.shows)
				piece.overlay = a_record.overlay;
			if (!piece.list && !piece.shows && !piece.clears)
				return true;
			// The next list keeps the binds, so it may read and write these too.
			piece.mirrors = a_record.mirrors;
			piece.writes = a_record.writes;
			RunInOrder(a_record, std::move(piece));
			return true;
		}

		/** @brief Gives the GPU what the thread's lists did, as the game's present would. */
		void SubmitRan(ThreadRecord& a_record)
		{
			if (std::exchange(a_record.ran, false))
				Side()->Submit();
		}

		/** @brief The thread's binds go, and with them a list that is poisoned. */
		void ResetContext(ThreadRecord& a_record)
		{
			if (std::exchange(a_record.poisoned, false)) {
				winrt::com_ptr<ID3D11CommandList> dropped;
				(void)a_record.context->FinishCommandList(FALSE, dropped.put());
				if (a_record.work) {
					static std::once_flag s_logged;
					std::call_once(s_logged, [&] {
						logger::warn("[ORG] foreign draws: {} draws with objects it made on the engine's device before the side device existed; its lists are dropped",
							a_record.firstCaller);
					});
				}
				// Without the list that clears the overlay, it still holds an older picture.
				if (std::exchange(a_record.clears, false))
					a_record.drawn = false;
				a_record.work = false;
				a_record.bytes = 0;
			} else
				a_record.context->ClearState();
			StartState(a_record);
			a_record.mirrors.clear();
			a_record.writes.clear();
			a_record.touched = false;
		}

		void LimitOpen(ThreadRecord& a_record)
		{
			if (a_record.bytes > kMaxOpenBytes && RunList(a_record))
				SubmitRan(a_record);
		}

		/** @brief Before a draw on the overlay is recorded. */
		void NoteOverlayDraw(ThreadRecord& a_record)
		{
			// The thread's draws before the scope are not under the movies, so they become a picture of their own.
			if (auto& scope = t_uiScope; scope.depth > 0 && !std::exchange(scope.drew, true) && a_record.drawn && !a_record.setAside)
				a_record.setAside = RunList(a_record, &a_record.before);
			BindOverlay(a_record);
			if (a_record.overlay && !std::exchange(a_record.drawn, true))
				a_record.clears = true;
		}

		void UseMirror(ThreadRecord& a_record, const EngineMirrors::MirrorPtr& a_mirror)
		{
			if (!a_mirror)
				return;
			// What came before it doesn't have to wait for a present.
			if (a_record.mirrors.empty() && a_record.work)
				RunList(a_record);
			EngineMirrors::AddUnique(a_record.mirrors, a_mirror);
			EngineMirrors::Want(a_mirror);
		}

		bool IsOverlay(ID3D11Resource* a_resource)
		{
			std::uint32_t tag = 0;
			UINT size = sizeof(tag);
			return a_resource && SUCCEEDED(a_resource->GetPrivateData(kOverlayTag, &size, &tag)) && size == sizeof(tag);
		}

		/** @brief Whether a_view is on an overlay: this thread's, another's or one a resize replaced. */
		bool IsOverlay(ID3D11RenderTargetView* a_view)
		{
			winrt::com_ptr<ID3D11Resource> resource;
			if (a_view)
				a_view->GetResource(resource.put());
			return IsOverlay(resource.get());
		}

		ThreadRecord* Record()
		{
			if (t_record)
				return t_record->context ? t_record.get() : nullptr;
			auto record = std::make_shared<ThreadRecord>();
			if (FAILED(SideDeviceOrNull()->CreateDeferredContext(0, record->context.put())) || !record->context) {
				logger::warn("[ORG] foreign draws: thread {} has no deferred context; its draws are dropped", ::GetCurrentThreadId());
				record->context = nullptr;
			} else {
				StartState(*record);
				{
					std::lock_guard guard(GetState().lock);
					GetState().threads.push_back(record);
				}
				// AtPresent drops the record of a thread that exited once its lists ran and its pictures went.
				struct AtExit
				{
					std::shared_ptr<ThreadRecord> record;
					~AtExit()
					{
						if (record)
							record->ended.store(true, std::memory_order_release);
					}
				};
				thread_local AtExit t_atExit;
				t_atExit.record = record;
			}
			t_record = record;
			return record->context ? record.get() : nullptr;
		}

		bool OwnDynamic(ID3D11Resource* a_resource)
		{
			return a_resource && !IsHandle(a_resource) && Detail::WithDescription(a_resource, []<class Desc>(const Desc& a_desc, auto) {
				return a_desc.Usage == D3D11_USAGE_DYNAMIC && (std::is_same_v<Desc, D3D11_BUFFER_DESC> || std::is_same_v<Desc, D3D11_TEXTURE2D_DESC>);
			});
		}

		/** @brief The size of a map of an OwnDynamic resource. */
		std::size_t MappedBytes(ID3D11Resource* a_resource, const D3D11_MAPPED_SUBRESOURCE* a_mapped)
		{
			std::size_t bytes = 0;
			Detail::WithDescription(a_resource, [&]<class Desc>(const Desc& a_desc, auto) {
				if constexpr (std::is_same_v<Desc, D3D11_BUFFER_DESC>)
					bytes = a_desc.ByteWidth;
				else if constexpr (std::is_same_v<Desc, D3D11_TEXTURE2D_DESC>)
					bytes = a_mapped ? std::size_t(a_mapped->RowPitch) * a_desc.Height : 0;
				return true;
			});
			return bytes;
		}

	}

	OuterCaller::OuterCaller(const void* a_caller) noexcept :
		previous(t_outerCaller)
	{
		// A caller inside another plugin's patch of a handle slot is judged by the patch's caller.
		if (!previous || !Util::CodeAddress::IsOwnCode(a_caller))
			t_outerCaller = Detail::ThroughPatches(a_caller);
	}

	OuterCaller::~OuterCaller() { t_outerCaller = previous; }

	const void* JudgedCaller(const void* a_caller) { return t_outerCaller && Util::CodeAddress::IsOwnCode(a_caller) ? t_outerCaller : a_caller; }

	bool IsForeign(const void* a_caller)
	{
		a_caller = JudgedCaller(a_caller);
		return !Util::CodeAddress::IsGameCode(a_caller) && !Util::CodeAddress::IsOwnCode(a_caller) && Enabled();
	}

	namespace
	{
		/** @brief The calling thread's record when the call is another plugin's, else null. */
		ThreadRecord* RecordFor(const void* a_caller)
		{
			if (!IsForeign(a_caller))
				return nullptr;
			auto* record = Record();
			if (record && record->firstCaller.empty()) {
				record->firstCaller = Util::CodeAddress::Describe(JudgedCaller(a_caller));
				logger::info("[ORG] foreign draws: thread {} records {} on the engine's context into a deferred context", ::GetCurrentThreadId(), record->firstCaller);
			}
			return record;
		}
	}

	ID3D11DeviceContext* Reader(const void* a_caller, bool a_targets)
	{
		auto* const record = RecordFor(a_caller);
		if (!record)
			return nullptr;
		if (a_targets) {
			record->touched = true;
			BindOverlay(*record);
		}
		return record->context.get();
	}

	ID3D11DeviceContext* For(const void* a_caller, Call a_call)
	{
		auto* const record = RecordFor(a_caller);
		if (!record)
			return nullptr;
		LimitOpen(*record);
		// The plugin's own list may draw on the back buffer it got.
		if ((a_call == Call::Draw && record->overlayTarget) || a_call == Call::List)
			NoteOverlayDraw(*record);
		record->touched = true;
		record->work |= a_call != Call::State;
		record->bytes += kCallBytes;
		return record->context.get();
	}

	void RunOpenList()
	{
		if (auto* const record = t_record.get(); record && record->context)
			RunList(*record);
	}

	bool WaitsForPresent() { return t_record && t_record->queued.load(std::memory_order_acquire) != 0; }

	void EndWorkerList()
	{
		if (auto* const record = t_record.get(); record && record->context && record->maps.empty() && !RunList(*record) && !record->framed)
			ResetContext(*record);
	}

	PictureScope::PictureScope(const DirectX::Image& a_image) :
		image(a_image)
	{
		t_picture = this;
	}

	PictureScope::~PictureScope() { t_picture = nullptr; }

	ID3D11Texture2D* PictureScope::TextureFor(ID3D11Resource* a_source)
	{
		winrt::com_ptr<ID3D11Texture2D> source;
		if (!a_source || FAILED(a_source->QueryInterface(IID_PPV_ARGS(source.put()))))
			return nullptr;
		if (IsHandle(a_source)) {
			const auto target = Targets::Identify(a_source);
			if (target != Targets::Colour(RE::RENDER_TARGETS::kFRAMEBUFFER) && target != Targets::Colour(RE::RENDER_TARGETS::kSCREENSHOT))
				return nullptr;
		} else if (!IsOverlay(a_source))
			return nullptr;
		// The plugin's texture has the source's shape, and a copy between unlike ones does nothing.
		D3D11_TEXTURE2D_DESC desc{};
		source->GetDesc(&desc);
		for (const auto& texture : textures) {
			D3D11_TEXTURE2D_DESC made{};
			texture->GetDesc(&made);
			if (made.Format == desc.Format)
				return texture.get();
		}
		DirectX::ScratchImage converted;
		const auto* pixels = &image;
		if (desc.Format != image.format)
			pixels = SUCCEEDED(DirectX::Convert(image, desc.Format, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted)) ? converted.GetImage(0, 0, 0) : nullptr;
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (pixels && desc.Width == image.width && desc.Height == image.height) {
			const CD3D11_TEXTURE2D_DESC shape(desc.Format, desc.Width, desc.Height, 1, 1, D3D11_BIND_SHADER_RESOURCE);
			const D3D11_SUBRESOURCE_DATA data{ pixels->pixels, static_cast<UINT>(pixels->rowPitch), 0 };
			if (FAILED(Side()->device->CreateTexture2D(&shape, &data, texture.put())))
				texture = nullptr;
		}
		if (!texture) {
			logger::error("[ORG] foreign draws: the picture ({}x{}) could not be made for a plugin that copies a {}x{} texture of format {}", image.width, image.height,
				desc.Width, desc.Height, static_cast<int>(desc.Format));
			return nullptr;
		}
		Util::SetResourceName(texture.get(), "ForeignDraws::Picture");
		return textures.emplace_back(std::move(texture)).get();
	}

	OrderedWork::OrderedWork(const void* a_caller, ID3D11Resource* a_destination, ID3D11Resource* a_source) :
		source(a_source), destination(a_destination)
	{
		auto* const side = Side();
		// A mirror stands for its engine texture, which plugins can read and not write.
		if (a_destination && (IsHandle(a_destination) || EngineMirrors::Of(a_destination)))
			return;
		if (auto* const picture = t_picture ? t_picture->TextureFor(a_source) : nullptr) {
			source = picture;
			context = side->immediate.get();
			return;
		}
		EngineMirrors::MirrorPtr mirror;
		if (a_source && IsHandle(a_source)) {
			source = EngineMirrors::Texture(*side, a_source, mirror);
			if (!source)
				return;
		} else
			mirror = EngineMirrors::Of(a_source);
		// A poisoned list is dropped, so this work doesn't go into it.
		if (const auto* const record = t_record.get();
			!mirror && !(record && !record->poisoned && (record->work || record->queued.load(std::memory_order_acquire)))) {
			context = side->immediate.get();
			return;
		}
		auto* const record = RecordFor(a_caller);
		if (!record)
			return;
		LimitOpen(*record);
		UseMirror(*record, mirror);
		record->touched = record->work = true;
		record->bytes += kCallBytes;
		NoteListWriteOf(a_destination);
		context = record->context.get();
		recorded = true;
	}

	OrderedWork::~OrderedWork()
	{
		if (context && !recorded)
			NoteSideWrite(destination);
	}

	void OrderedWork::Update(UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch, UINT a_depthPitch) const
	{
		if (!recorded || !destination || !a_data)
			return context->UpdateSubresource(destination, a_subresource, a_box, a_data, a_rowPitch, a_depthPitch);
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::size_t bytes = 0;
		Detail::WithDescription(destination, [&]<class Desc>(const Desc& a_desc, auto) {
			if constexpr (std::is_same_v<Desc, D3D11_BUFFER_DESC>) {
				bytes = a_desc.ByteWidth;
			} else {
				format = a_desc.Format;
				if constexpr (std::is_same_v<Desc, D3D11_TEXTURE1D_DESC>)
					bytes = a_rowPitch;
				else if constexpr (std::is_same_v<Desc, D3D11_TEXTURE2D_DESC>)
					bytes = std::size_t(a_rowPitch) * (a_box ? a_box->bottom - a_box->top : a_desc.Height);
				else
					bytes = std::size_t(a_depthPitch) * (a_box ? a_box->back - a_box->front : a_desc.Depth);
			}
			return true;
		});
		if (t_record)
			t_record->bytes += bytes;
		// Without driver command lists, D3D11's deferred contexts add the box's offset to the data's address (see UpdateSubresource's docs).
		static const bool s_offsetsData = [] {
			D3D11_FEATURE_DATA_THREADING threading{};
			return FAILED(Side()->device->CheckFeatureSupport(D3D11_FEATURE_THREADING, &threading, sizeof(threading))) || !threading.DriverCommandLists;
		}();
		auto* data = static_cast<const std::byte*>(a_data);
		if (a_box && s_offsetsData) {
			const bool blocks = format != DXGI_FORMAT_UNKNOWN && DirectX::IsCompressed(format);
			const std::size_t texels = blocks ? 4 : 1;
			const std::size_t texelBytes = format == DXGI_FORMAT_UNKNOWN ? 1 : DirectX::BitsPerPixel(format) * texels * texels / 8;
			data -= std::size_t(a_box->front) * a_depthPitch + a_box->top / texels * a_rowPitch + a_box->left / texels * texelBytes;
		}
		context->UpdateSubresource(destination, a_subresource, a_box, data, a_rowPitch, a_depthPitch);
	}

	namespace
	{
		struct ListTargets
		{
			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> views{};
			UINT count = 0;
			ID3D11DepthStencilView* depth = nullptr;
			ID3D11RenderTargetView* overlay = nullptr;
		};

		void ResolveTargets(ThreadRecord& a_record, ListTargets& a_out, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth)
		{
			a_out.count = (std::min)(a_count, static_cast<UINT>(a_out.views.size()));
			for (UINT i = 0; i < a_out.count && a_views; ++i) {
				// A handle stands for an engine target. A plugin's own view of the back buffer may be of another thread's overlay, or of one a resize
				// replaced. The first of them draws on the overlay and the others on nothing: D3D11 refuses a view bound to two slots.
				if (a_views[i] && (IsHandle(a_views[i]) || IsOverlay(a_views[i]))) {
					if (!a_out.overlay)
						a_out.views[i] = a_out.overlay = OverlayTarget(a_record);
				} else {
					a_out.views[i] = a_views[i];
					NoteListWrite(a_views[i]);
				}
			}
			ID3D11DepthStencilView* depth = a_depth;
			if (a_depth) {
				EngineMirrors::MirrorPtr used = IsHandle(a_depth) ? nullptr : EngineMirrors::Of(a_depth);
				if (IsHandle(a_depth))
					depth = EngineMirrors::DepthStencil(*Side(), a_depth, used);
				UseMirror(a_record, used);
			}
			a_out.depth = depth;
		}

		void TargetsBound(ThreadRecord& a_record, const ListTargets& a_targets)
		{
			a_record.overlayTarget = a_targets.overlay != nullptr;
			a_record.overlayUnbound = false;
			if (const bool onOverlay = IsOverlay(a_targets.views[0]); std::exchange(a_record.onOverlay, onOverlay) != onOverlay && a_record.blend)
				ApplyBlend(a_record.context.get(), a_record);
		}
	}

	void SetRenderTargets(ID3D11DeviceContext* a_context, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth)
	{
		auto& record = *t_record;
		ListTargets targets;
		ResolveTargets(record, targets, a_count, a_views, a_depth);
		a_context->OMSetRenderTargets(targets.count, a_views ? targets.views.data() : nullptr, targets.depth);
		TargetsBound(record, targets);
	}

	void SetRenderTargetsAndViews(ID3D11DeviceContext* a_context, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth,
		UINT a_uavStart, UINT a_uavCount, ID3D11UnorderedAccessView* const* a_uavs, const UINT* a_initialCounts)
	{
		auto& record = *t_record;
		if (a_uavs && a_uavCount != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
			for (UINT i = 0; i < a_uavCount && i < D3D11_1_UAV_SLOT_COUNT; ++i)
				NoteListWrite(a_uavs[i]);
		if (a_count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
			BindOverlay(record);
			return a_context->OMSetRenderTargetsAndUnorderedAccessViews(a_count, nullptr, nullptr, a_uavStart, a_uavCount, a_uavs, a_initialCounts);
		}
		ListTargets targets;
		ResolveTargets(record, targets, a_count, a_views, a_depth);
		a_context->OMSetRenderTargetsAndUnorderedAccessViews(targets.count, a_views ? targets.views.data() : nullptr, targets.depth, a_uavStart, a_uavCount, a_uavs,
			a_initialCounts);
		TargetsBound(record, targets);
	}

	void SetBlendState(ID3D11DeviceContext* a_context, ID3D11BlendState* a_state, const FLOAT a_factor[4], UINT a_sampleMask)
	{
		auto* const record = t_record.get();
		if (!record)
			return a_context->OMSetBlendState(a_state, a_factor, a_sampleMask);
		record->blend.copy_from(a_state);
		if (a_factor)
			std::copy_n(a_factor, 4, record->blendFactor.begin());
		else
			record->blendFactor.fill(1.0f);
		record->sampleMask = a_sampleMask;
		ApplyBlend(a_context, *record);
	}

	void GetBlendState(ID3D11BlendState** a_state, FLOAT a_factor[4], UINT* a_sampleMask)
	{
		const auto* const record = t_record.get();
		if (a_state) {
			*a_state = nullptr;
			if (record && record->blend)
				record->blend.copy_to(a_state);
		}
		if (a_factor)
			for (int i = 0; i < 4; ++i)
				a_factor[i] = record ? record->blendFactor[i] : 1.0f;
		if (a_sampleMask)
			*a_sampleMask = record ? record->sampleMask : 0xffffffffu;
	}

	void NoteStateReset()
	{
		if (auto* const record = t_record.get())
			ResetState(*record, false);
	}

	ID3D11RenderTargetView* ClearTarget(ID3D11RenderTargetView* a_view)
	{
		auto* const record = t_record.get();
		if (!record)
			return a_view;
		if (IsOverlay(a_view)) {
			// The overlay starts each frame empty, so a clear counts only after a draw.
			record->work |= record->drawn;
			return OverlayTarget(*record);
		}
		record->work = true;
		return a_view;
	}

	void ClearState(ID3D11DeviceContext* a_context)
	{
		a_context->ClearState();
		if (auto* const record = t_record.get())
			StartState(*record);
	}

	namespace
	{
		/** @brief A discard or no-overwrite map of a dynamic resource, whose write the deferred context keeps in order. */
		HRESULT MapInList(ThreadRecord& a_record, ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out)
		{
			HRESULT result = a_record.context->Map(a_resource, a_subresource, a_type, a_flags, a_out);
			// A deferred context takes a no-overwrite map only after a discard in the same list, which may have been cut since. The draws read only
			// what the plugin appended, so new memory serves.
			if (FAILED(result) && a_type == D3D11_MAP_WRITE_NO_OVERWRITE)
				result = a_record.context->Map(a_resource, a_subresource, a_type = D3D11_MAP_WRITE_DISCARD, a_flags, a_out);
			if (SUCCEEDED(result)) {
				a_record.touched = a_record.work = true;
				if (a_type == D3D11_MAP_WRITE_DISCARD)
					a_record.bytes += MappedBytes(a_resource, a_out);
				a_record.maps.emplace_back(a_resource, a_subresource);
			}
			return result;
		}
	}

	HRESULT Map(const void* a_caller, ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out)
	{
		const bool appends = a_type == D3D11_MAP_WRITE_DISCARD || a_type == D3D11_MAP_WRITE_NO_OVERWRITE;
		if (appends && OwnDynamic(a_resource))
			if (auto* const record = Record())
				return MapInList(*record, a_resource, a_subresource, a_type, a_flags, a_out);

		RunOpenList();
		auto& side = *Side();
		const auto map = [&](UINT a_with) {
			const HRESULT result = side.immediate->Map(a_resource, a_subresource, a_type, a_with, a_out);
			if (SUCCEEDED(result))
				GetState().mapped.push_back(a_resource);
			return result;
		};
		const bool mayWait = !appends && !(a_flags & D3D11_MAP_FLAG_DO_NOT_WAIT);
		HRESULT result = S_OK;
		bool early = false;
		std::uint64_t written = 0;
		{
			const SideDevice::ContextLock context(side);
			early = !appends && QueuedWrite(a_resource);
			if (early && !mayWait) {
				if (a_out)
					*a_out = {};
				return DXGI_ERROR_WAS_STILL_DRAWING;
			}
			result = map(mayWait ? a_flags | D3D11_MAP_FLAG_DO_NOT_WAIT : a_flags);
			if (mayWait && result == DXGI_ERROR_WAS_STILL_DRAWING)
				written = side.Signal();
		}
		// The present that runs the copy may itself wait for this thread, so the map can't wait for it.
		if (early)
			PluginGaps::Note(JudgedCaller(a_caller), "ID3D11DeviceContext", "Map",
				"of a copy that runs at the next present, so it gets what the resource held before: zeros the first time, which makes a picture taken this way black. Mapping it a few frames later works, and DO_NOT_WAIT tells when");
		if (result != DXGI_ERROR_WAS_STILL_DRAWING)
			return result;
		if (!mayWait) {
			// A plugin that asks again and again needs the GPU to have the copy.
			if (t_record)
				SubmitRan(*t_record);
			return result;
		}
		// Not under the context's lock, which the present takes.
		side.Submit();
		side.Wait(written);
		const SideDevice::ContextLock context(side);
		return map(a_flags);
	}

	void Unmap(ID3D11Resource* a_resource, UINT a_subresource)
	{
		if (auto* const record = t_record.get()) {
			if (const auto open = std::ranges::find(record->maps, std::pair{ a_resource, a_subresource }); open != record->maps.end()) {
				record->maps.erase(open);
				record->context->Unmap(a_resource, a_subresource);
				NoteListWriteOf(a_resource);
				LimitOpen(*record);
				return;
			}
		}
		auto& side = *Side();
		{
			const SideDevice::ContextLock context(side);
			side.immediate->Unmap(a_resource, a_subresource);
			auto& mapped = GetState().mapped;
			if (const auto open = std::ranges::find(mapped, a_resource); open != mapped.end())
				mapped.erase(open);
		}
		NoteSideWrite(a_resource);
	}

	void BeginUiLayers()
	{
		if (auto& scope = t_uiScope; scope.depth++ == 0)
			scope = { .depth = 1 };
	}

	int CutUiLayer()
	{
		auto& scope = t_uiScope;
		auto* const record = t_record.get();
		if (scope.depth == 0 || !record || !record->drawn || !scope.drew || scope.cut >= kMaxUiLayers || !RunList(*record, &LayerRings()[scope.cut]))
			return -1;
		scope.drew = false;
		static std::once_flag s_logged;
		std::call_once(s_logged, [&] {
			logger::info("[ORG] foreign draws: {} draws inside a menu's display on thread {}; its draws go under the movies displayed after them", record->firstCaller,
				::GetCurrentThreadId());
		});
		return scope.cut++;
	}

	void EndUiLayers()
	{
		auto& scope = t_uiScope;
		if (scope.depth == 0 || --scope.depth > 0)
			return;
		// A scope on another thread that cut nothing leaves the layers alone.
		static std::atomic<DWORD> s_drawing{ 0 };
		const auto thread = ::GetCurrentThreadId();
		if (scope.cut == 0 && s_drawing.load(std::memory_order_relaxed) != thread)
			return;
		s_drawing.store(thread, std::memory_order_relaxed);
		for (int i = scope.cut; i < kMaxUiLayers; ++i)
			EndPictures(LayerRings()[i]);
	}

	void EndThreadFrame()
	{
		auto* const record = t_record.get();
		if (!record || !record->context)
			return;
		record->framed = true;
		// A list can't end with a map open.
		if (!record->maps.empty())
			return;
		if (record->poisoned)
			ResetContext(*record);
		const bool shows = record->drawn;
		RunList(*record, shows ? &record->top : nullptr);
		if (!shows)
			EndPictures(record->top);
		if (!std::exchange(record->setAside, false))
			EndPictures(record->before);
		if (record->touched)
			ResetContext(*record);
		SubmitRan(*record);
	}

	ID3D11Device* NativeDevice(const void* a_caller) { return IsForeign(a_caller) ? SideDeviceOrNull() : nullptr; }

	ID3D11DeviceContext* NativeImmediate(const void* a_caller) { return IsForeign(a_caller) ? SideImmediateOrNull() : nullptr; }

	HRESULT NativeBackBuffer(const void* a_caller, REFIID a_riid, void** a_out)
	{
		if (!NativeDevice(a_caller))
			return E_NOINTERFACE;
		// Whichever thread binds a view of it draws on that thread's own overlay.
		auto* const record = Record();
		if (!record || !OverlayTarget(*record))
			return E_FAIL;
		static std::once_flag s_logged;
		std::call_once(s_logged, [&] {
			logger::info("[ORG] foreign draws: {} asked for the back buffer and gets the overlay target", Util::CodeAddress::Describe(a_caller));
		});
		return record->overlay->texture->QueryInterface(a_riid, a_out);
	}

	void AdoptSideObject(ID3D11DeviceChild* a_object) { SideObjects::Adopt(SideDeviceOrNull(), a_object); }

	namespace
	{
		class PluginMultithread final : public ID3D10Multithread
		{
		public:
			PluginMultithread(IUnknown* a_handle, winrt::com_ptr<ID3D10Multithread> a_side) :
				side(std::move(a_side))
			{
				handle.copy_from(a_handle);
			}

			// It is one more interface of the handle, which answers for every other one.
			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_riid != __uuidof(ID3D10Multithread))
					return handle->QueryInterface(a_riid, a_out);
				AddRef();
				*a_out = static_cast<ID3D10Multithread*>(this);
				return S_OK;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = --references;
				if (left == 0)
					delete this;
				return left;
			}
			void STDMETHODCALLTYPE Enter() override { side->Enter(); }
			void STDMETHODCALLTYPE Leave() override { side->Leave(); }
			BOOL STDMETHODCALLTYPE SetMultithreadProtected(BOOL a_protect) override { return Asked().exchange(a_protect ? TRUE : FALSE); }
			BOOL STDMETHODCALLTYPE GetMultithreadProtected() override { return Asked().load(); }

		private:
			/** @brief What plugins asked for last. The game's own device starts unprotected. */
			static std::atomic<BOOL>& Asked()
			{
				static std::atomic<BOOL> s_asked{ FALSE };
				return s_asked;
			}

			std::atomic<ULONG> references{ 1 };
			winrt::com_ptr<IUnknown> handle{ nullptr };
			winrt::com_ptr<ID3D10Multithread> side;
		};
	}

	HRESULT QueryMultithread(IUnknown* a_handle, void** a_out)
	{
		if (!a_out)
			return E_POINTER;
		*a_out = nullptr;
		auto* const immediate = SideImmediateOrNull();
		winrt::com_ptr<ID3D10Multithread> side;
		if (!immediate || FAILED(immediate->QueryInterface(IID_PPV_ARGS(side.put()))))
			return E_NOINTERFACE;
		*a_out = static_cast<ID3D10Multithread*>(new PluginMultithread(a_handle, std::move(side)));
		return S_OK;
	}

	std::unique_lock<std::recursive_mutex> SerializeForeignHook(const void* a_target)
	{
		static std::recursive_mutex s_lock;
		if (!a_target || !IsForeign(a_target))
			return {};
		static std::once_flag s_logged;
		std::call_once(s_logged, [&] {
			logger::info("[ORG] foreign draws: {} hooks menus' PostDisplay or Present, which native can run on two threads; its calls take turns",
				Util::CodeAddress::Describe(a_target));
		});
		return std::unique_lock(s_lock);
	}

	void PoisonList()
	{
		if (auto* record = t_record.get())
			record->poisoned = true;
	}

	bool AnyHandle(std::initializer_list<const void*> a_objects)
	{
		return std::ranges::any_of(a_objects, [](const void* a_object) { return a_object && IsHandle(a_object); });
	}

	ID3D11ShaderResourceView* ShaderResource(ID3D11ShaderResourceView* a_view)
	{
		if (!a_view)
			return Plain(a_view);
		EngineMirrors::MirrorPtr used;
		ID3D11ShaderResourceView* view = a_view;
		if (IsHandle(a_view))
			view = EngineMirrors::ShaderResource(*Side(), a_view, used);
		else
			used = EngineMirrors::Of(a_view);
		if (t_record)
			UseMirror(*t_record, used);
		return view;
	}

	HRESULT CreateSideShaderResourceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc, ID3D11ShaderResourceView** a_out)
	{
		return EngineMirrors::CreateShaderResourceView(*Side(), a_resource, a_desc, a_out);
	}

	HRESULT CreateSideDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc, ID3D11DepthStencilView** a_out)
	{
		return EngineMirrors::CreateDepthStencilView(*Side(), a_resource, a_desc, a_out);
	}

	bool DescribeSideTexture(ID3D11Texture2D* a_texture, D3D11_TEXTURE2D_DESC& a_desc)
	{
		if (!a_texture || IsHandle(a_texture))
			return false;
		auto* side = Side();
		if (!side)
			return false;
		winrt::com_ptr<ID3D11Device> owner;
		a_texture->GetDevice(owner.put());
		if (owner.get() != side->device.get())
			return false;
		a_texture->GetDesc(&a_desc);
		// Read level by level.
		return a_desc.SampleDesc.Count == 1 && a_desc.MipLevels != 0;
	}

	std::uint64_t WatchSideTexture(ID3D11Texture2D* a_texture, SideMappedCallback a_onMapped)
	{
		SideWatch watch;
		if (!a_onMapped || !DescribeSideTexture(a_texture, watch.desc))
			return 0;
		watch.texture.copy_from(a_texture);
		watch.onMapped = std::move(a_onMapped);
		watch.fresh = watch.making = true;
		const auto desc = watch.desc;
		// The caller's own draws into it count as recorded before the watch, so they have to be in the queue or done.
		if (t_record && std::ranges::find(t_record->writes, a_texture) != t_record->writes.end())
			RunOpenList();
		std::uint64_t token = 0;
		{
			auto& watches = Watches();
			std::scoped_lock lock(watches.lock);
			token = watch.token = watches.next++;
			watches.watches.push_back(std::move(watch));
			watches.Count();
		}
		MakeStagingLater(token, desc);
		return token;
	}

	void UnwatchSideTexture(std::uint64_t a_token)
	{
		if (!a_token)
			return;
		auto& watches = Watches();
		SideWatch ended;  // its textures go after the lock
		std::scoped_lock lock(watches.lock);
		const auto watch = std::ranges::find(watches.watches, a_token, &SideWatch::token);
		if (watch == watches.watches.end())
			return;
		ended = std::move(*watch);
		watches.watches.erase(watch);
		if (ended.mapping)
			watches.ended.push_back({ std::move(ended.staging), std::move(ended.mapping) });
		watches.Count();
	}

	void NoteSideWrite(ID3D11Resource* a_resource)
	{
		auto& watches = Watches();
		if (!a_resource || watches.count.load(std::memory_order_acquire) == 0)
			return;
		std::scoped_lock lock(watches.lock);
		for (auto& watch : watches.watches)
			if (watch.texture.get() == a_resource)
				watch.dirty = true;
	}

	void NoteListWrite(ID3D11View* a_view)
	{
		if (!a_view || !t_record)
			return;
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		NoteListWriteOf(resource.get());
	}

	namespace
	{
		/** @brief Copies the engine textures that the queues read, then runs them. True when anything ran. */
		bool RunQueues(SideDevice::Backend& a_side, std::span<const std::shared_ptr<ThreadRecord>> a_threads)
		{
			if (std::ranges::none_of(a_threads, [](const auto& a_thread) { return a_thread->queued.load(std::memory_order_acquire) != 0; }))
				return false;
			std::vector<EngineMirrors::MirrorPtr> mirrors;
			std::uint64_t last = 0;
			{
				const SideDevice::ContextLock context(a_side);
				last = GetState().order;
				for (const auto& thread : a_threads)
					for (const auto& piece : thread->queue)
						for (const auto& mirror : piece.mirrors)
							EngineMirrors::AddUnique(mirrors, mirror);
			}
			EngineMirrors::Refresh(mirrors);
			const SideDevice::ContextLock context(a_side);
			// A list queued meanwhile may read a mirror that has no copy yet.
			for (const auto& thread : a_threads)
				RunQueue(a_side, *thread, last);
			return true;
		}

		/** @brief a_visit(ring, Backend::Finished()) for each thread's rings in the order they are drawn, then with a_layers for the UI layers'. */
		template <class Visit>
		void ForRings(bool a_layers, const Visit& a_visit)
		{
			auto& state = GetState();
			std::scoped_lock lock(state.lock);
			if (state.threads.empty())
				return;
			const auto finished = Side()->Finished();
			const auto visit = [&](Ring& a_ring) {
				std::scoped_lock ringLock(a_ring.lock);
				a_visit(a_ring, finished);
			};
			for (const auto& thread : state.threads) {
				visit(thread->before);
				visit(thread->top);
			}
			if (a_layers)
				for (auto& ring : LayerRings())
					visit(ring);
		}
	}

	void AtPresent()
	{
		auto* const side = Enabled() ? Side() : nullptr;
		if (!side)
			return;
		EndThreadFrame();
		RefreshSideWatches();
		auto& state = GetState();
		std::vector<std::shared_ptr<ThreadRecord>> threads;
		{
			std::scoped_lock lock(state.lock);
			threads = state.threads;
		}
		// Nobody else records into the open list of a thread that exited.
		const auto ended = [](const ThreadRecord& a_thread) { return a_thread.ended.load(std::memory_order_acquire); };
		for (const auto& thread : threads)
			if (ended(*thread)) {
				RunList(*thread);
				SubmitRan(*thread);
			}
		const bool ran = RunQueues(*side, threads);
		BeginFreshWatches(*side);
		if (ran)
			side->Submit();

		const auto finished = side->Finished();
		for (auto& ring : LayerRings())
			DropStale(ring, finished);
		for (const auto& thread : threads) {
			const bool before = DropStale(thread->before, finished), top = DropStale(thread->top, finished);
			if (!before || !top || !ended(*thread) || thread->queued.load(std::memory_order_acquire))
				continue;
			std::scoped_lock lock(state.lock);
			std::erase(state.threads, thread);
		}
	}

	void DescribeForPlugin(const void* a_caller, const ID3D11Texture2D* a_texture, D3D11_TEXTURE2D_DESC& a_desc)
	{
		// CS's own calls get the real size, also inside a plugin's call, so an OuterCaller doesn't count here.
		a_caller = Detail::ThroughPatches(a_caller);
		if (Util::CodeAddress::IsOwnCode(a_caller) || Util::CodeAddress::IsGameCode(a_caller) || !Enabled())
			return;
		if (const auto demand = Targets::DemandTargetOf(a_texture))
			a_desc = demand->desc;
	}

	bool HasNativeOverlay()
	{
		bool any = false;
		ForRings(false, [&](Ring& a_ring, std::uint64_t a_finished) { any |= ShownSlot(a_ring, a_finished) != nullptr; });
		return any;
	}

	void DrawNativeOverlay()
	{
		ForRings(false, [](Ring& a_ring, std::uint64_t a_finished) {
			auto* const slot = ShownSlot(a_ring, a_finished);
			if (!slot)
				return;
			ReadSlot(*slot);
			ImGui::GetBackgroundDrawList()->AddImage(ImTextureRef(static_cast<ImTextureID>(reinterpret_cast<std::uintptr_t>(slot->view.get()))), ImVec2(0.0f, 0.0f),
				ImVec2(static_cast<float>(slot->width), static_cast<float>(slot->height)));
		});
	}

	winrt::com_ptr<ID3D11ShaderResourceView> UiLayerView(int a_index)
	{
		if (a_index < 0 || a_index >= kMaxUiLayers || !Enabled())
			return nullptr;
		auto& ring = LayerRings()[a_index];
		std::scoped_lock lock(ring.lock);
		auto* const slot = ShownSlot(ring, Side()->Finished());
		if (!slot)
			return nullptr;
		ReadSlot(*slot);
		return slot->view;
	}

	bool ResolvePicture(const ID3D11ShaderResourceView* a_view, std::uint32_t& a_index, std::shared_ptr<const void>& a_owner)
	{
		bool found = false;
		ForRings(true, [&](Ring& a_ring, std::uint64_t) {
			for (const auto& slot : a_ring.slots)
				if (slot.binding && slot.view.get() == a_view) {
					a_index = slot.binding.Index();
					a_owner = slot.binding.Owner();
					found = true;
				}
		});
		return found;
	}

	void Install()
	{
		Snapshot::RegisterUpdateEnd([](const Snapshot::FrameSnapshot&) { EndThreadFrame(); });
	}
}
