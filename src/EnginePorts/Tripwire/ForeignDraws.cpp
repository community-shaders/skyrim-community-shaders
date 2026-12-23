#include "EnginePorts/Tripwire/ForeignDraws.h"

#include "Features/HDRDisplay.h"
#include "Globals.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/ForeignDraws/EngineMirrors.h"
#include "EnginePorts/Tripwire/ForeignDraws/Readbacks.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideDevice.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideObjects.h"
#include "EnginePorts/Tripwire/GuestDevice.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/ImGuiBasicRHI.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

#include <imgui.h>
#include <rhi_helpers.h>
#include "Snapshot/Publication.h"
#include "Utils/D3D.h"
#include "Utils/Switches.h"

#include <DirectXTex.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace RenderGraph::Engine::Tripwire::ForeignDraws
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		/** @brief A list not replaced by its thread's boundary for this long is dropped: the thread stopped reaching boundaries. */
		constexpr auto kStaleList = std::chrono::seconds(1);

		/**
		 * @brief The most plugins' work one thread may have waiting for a present. Presents take it every frame, so only a game that
		 * updates without rendering for a long time gets there.
		 */
		constexpr std::size_t kMaxWaitingBytes = 256u << 20;
		constexpr std::size_t kListBytes = 64u << 10;  // what a finished list itself is counted as
		constexpr std::size_t kCallBytes = 256;        // and a call recorded in one

		/**
		 * @brief A list cut from a thread's open list, with the mirrors it reads and the watched textures it writes. In native mode a
		 * thread's frame is a sequence of these, cut where its draws change between the overlay and the plugin's own resources.
		 */
		struct Piece
		{
			winrt::com_ptr<ID3D11CommandList> list;  // null once it ran and may not run again; the piece then stays for its place in the overlay
			std::vector<EngineMirrors::MirrorPtr> mirrors;
			std::vector<ID3D11Resource*> writes;
			std::uint64_t order = 0;  // its place among all lists cut, on any thread (NextOrder)
			bool once = false;        // draws, copies or computes into the plugin's own resources, so it runs exactly once (native)
			bool overlay = false;     // draws on the overlay, which runs again whenever the overlay is made anew
			bool keep = false;        // writes data its plugin may not write again (maps, depth clears): run even when it was replaced
			bool ran = false;
			std::size_t bytes = 0;                    // what it is counted as (kMaxWaitingBytes)
			std::vector<Readbacks::Write> readbacks;  // staging resources it copies into
			std::shared_ptr<void> waiting;            // counts it in its thread's onceWaiting until it ran or is dropped
		};

		std::uint64_t NextOrder()
		{
			static std::atomic<std::uint64_t> s_order{ 0 };
			return s_order.fetch_add(1, std::memory_order_relaxed) + 1;
		}

		/** @brief One recording thread's deferred context and its latest finished lists. */
		struct ThreadRecord
		{
			// The owning thread only.
			winrt::com_ptr<ID3D11DeviceContext> context;
			bool touched = false;  // a call went into the open list
			bool drew = false;     // a draw went into the open list
			bool dispatched = false;  // a dispatch went into the open list (RunCompute)
			bool ranCompute = false;  // RunCompute ran a list since the thread's last boundary
			bool poisoned = false; // the open list binds a null shader, input layout or geometry buffer (PoisonList)
			std::vector<std::pair<ID3D11Resource*, UINT>> maps;  // maps open on the deferred context
			std::string firstCaller;
			winrt::com_ptr<ID3D11BlendState> blend;  // as the plugin bound it (ApplyBlend)
			std::array<float, 4> blendFactor{ 1.0f, 1.0f, 1.0f, 1.0f };
			UINT sampleMask = 0xffffffffu;
			bool onOverlay = true;  // render target 0 is the overlay
			// Native mode: what a draw writes with the targets bound now, and what the open list holds, as Piece names it.
			bool overlayTarget = true;
			bool ownTarget = false;
			bool ownViews = false;  // unordered access views bound with the targets
			bool streamOutput = false;
			bool once = false;
			bool overlay = false;
			bool keep = false;
			std::size_t bytes = 0;
			std::vector<Readbacks::Write> readbacks;
			std::shared_ptr<std::atomic<std::uint32_t>> onceWaiting = std::make_shared<std::atomic<std::uint32_t>>(0);  // once pieces that did not run yet
			std::vector<EngineMirrors::MirrorPtr> mirrors;  // engine textures the open list reads through their mirrors
			std::vector<ID3D11Resource*> writes;            // watched side textures the open list writes (WatchSideTexture)
			std::vector<Piece> pieces;  // the top overlay's pieces cut since the last boundary

			// Under lock: the owner sets them at its boundary, the presenting thread reads them.
			std::mutex lock;
			std::vector<Piece> latest;  // the thread's last frame, run in order into the top overlay
			// Each runs once at the next present, before latest, in the order cut: the pieces of replaced frames that no present ran and that
			// have to run (Piece::once and keep), and a list that ended at a boundary without a draw (the plugin's maps after its last draw,
			// such as a video frame for the next frame's draws). A plugin's map lives only in its list, and it may never write the same
			// data again.
			std::vector<Piece> owed;
			std::size_t dropped = 0;  // pieces dropped since the last present (kMaxWaitingBytes)
			Clock::time_point boundary{};

			std::atomic<bool> ended{ false };  // its thread exited and adds no more lists
		};

		/** @brief The overlay target every list draws on, and the composite's objects. */
		struct Overlay
		{
			std::mutex lock;
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11RenderTargetView> rtv;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			UINT width = 0, height = 0;
		};

		struct Composer
		{
			bool tried = false;
			winrt::com_ptr<ID3D11VertexShader> vs;
			winrt::com_ptr<ID3D11PixelShader> ps;
			winrt::com_ptr<ID3D11BlendState> blend;
			winrt::com_ptr<ID3D11DepthStencilState> depth;
			winrt::com_ptr<ID3D11RasterizerState> raster;
			winrt::com_ptr<ID3D11Buffer> constants;
			winrt::com_ptr<ID3D11DeviceContext> context;  // the presenting thread's, for the composite's own list
		};

		/** @brief Guest mode's texture for one UI layer, written at the present, read by the next frames' displays. */
		struct GuestLayer
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			UINT width = 0, height = 0;
			bool written = false;  // holds a run of its layer's list
		};

		struct State
		{
			std::mutex lock;
			std::vector<std::shared_ptr<ThreadRecord>> threads;
			Overlay overlay;
			Composer composer;
			std::mutex guestLayersLock;
			std::array<GuestLayer, kMaxUiLayers> guestLayers;
		};

		State& GetState()
		{
			static State state;
			return state;
		}

		/** @brief Whether any of a_pieces waits for its first run. */
		bool Waiting(const std::vector<Piece>& a_pieces)
		{
			return std::ranges::any_of(a_pieces, [](const Piece& a_piece) { return !a_piece.ran; });
		}

		bool DrawsOverlay(const std::vector<Piece>& a_pieces)
		{
			return std::ranges::any_of(a_pieces, [](const Piece& a_piece) { return a_piece.overlay; });
		}

		/** @brief a_pieces are replaced: those that did not run and have to go to a_owed, and the rest go. */
		void Owe(std::vector<Piece>&& a_pieces, std::vector<Piece>& a_owed)
		{
			for (auto& piece : a_pieces)
				if (!piece.ran && (piece.once || piece.keep))
					a_owed.push_back(std::move(piece));
			a_pieces.clear();
		}

		/**
		 * @brief The present is about to run a_pieces up to the one of a_order. A piece that may not run again gives up its list, and only
		 * the overlay's pieces stay. False when a_order is not there any more: its thread replaced the frame meanwhile, so what has
		 * to run once is owed and runs at the next present.
		 */
		bool Claim(std::vector<Piece>& a_pieces, std::uint64_t a_order)
		{
			if (std::ranges::find(a_pieces, a_order, &Piece::order) == a_pieces.end())
				return false;
			for (auto& piece : a_pieces) {
				if (piece.order > a_order)
					continue;
				piece.ran = true;
				if (piece.once) {
					piece.list = nullptr;
					piece.mirrors.clear();
					piece.readbacks.clear();
					piece.waiting.reset();
				}
			}
			std::erase_if(a_pieces, [](const Piece& a_piece) { return a_piece.ran && !a_piece.overlay; });
			return true;
		}

		/**
		 * @brief Drops the oldest of a_owed, then of a_latest, until what waits fits kMaxWaitingBytes. The first drop is logged, and the
		 * next present logs how many there were (a_dropped).
		 */
		void LimitWaiting(std::vector<Piece>& a_owed, std::vector<Piece>* a_latest, std::size_t& a_dropped, const std::string& a_plugin)
		{
			std::size_t bytes = 0;
			const auto count = [&](const std::vector<Piece>& a_pieces) {
				for (const auto& piece : a_pieces)
					if (!piece.ran)
						bytes += piece.bytes;
			};
			count(a_owed);
			if (a_latest)
				count(*a_latest);
			if (bytes <= kMaxWaitingBytes)
				return;
			if (a_dropped == 0)
				logger::warn("[ORG] foreign draws: no frame was rendered for so long that {}'s waiting D3D11 work is over {} MB; its oldest is dropped, so textures it drew may stay empty",
					a_plugin, kMaxWaitingBytes >> 20);
			const auto drop = [&](std::vector<Piece>& a_pieces) {
				std::size_t gone = 0;
				for (; gone < a_pieces.size() && bytes > kMaxWaitingBytes; ++gone) {
					if (a_pieces[gone].ran)
						continue;
					bytes -= a_pieces[gone].bytes;
					Readbacks::Done(a_pieces[gone].readbacks);
					++a_dropped;
				}
				a_pieces.erase(a_pieces.begin(), a_pieces.begin() + static_cast<std::ptrdiff_t>(gone));
			};
			drop(a_owed);
			if (a_latest)
				drop(*a_latest);
		}

		/** @brief A present takes what waits: how much was dropped before it (LimitWaiting). */
		void ReportDropped(std::size_t& a_dropped, const std::string& a_plugin)
		{
			if (const auto dropped = std::exchange(a_dropped, 0))
				logger::warn("[ORG] foreign draws: frames are rendered again; {} pieces of {}'s D3D11 work were dropped meanwhile", dropped, a_plugin);
		}

		/**
		 * @brief The UI layers the last UI scope cut (EndUiLayers), which the present runs into their textures. A layer's pieces are run
		 * until a scope replaces them, and all go after a second without a scope's end. Pieces that go before a present ran them
		 * are owed as ThreadRecord::owed.
		 */
		struct UiLayers
		{
			std::mutex lock;
			std::array<std::vector<Piece>, kMaxUiLayers> layers;
			std::vector<Piece> owed;
			std::size_t dropped = 0;
			std::string plugin;  // whose draws they are, for the log
			Clock::time_point published{};
			DWORD thread = 0;  // the thread whose scope published them

			/** @brief Under lock: a_pieces take layer a_index's place. */
			void Replace(int a_index, std::vector<Piece>&& a_pieces)
			{
				Owe(std::move(layers[a_index]), owed);
				layers[a_index] = std::move(a_pieces);
			}
		};

		UiLayers& PublishedUiLayers()
		{
			static UiLayers s_layers;
			return s_layers;
		}

		/** @brief The calling thread's UI scope (BeginUiLayers): its depth, the layers cut in it so far and the next layer's pieces. */
		struct UiScope
		{
			int depth = 0;
			int cut = 0;
			std::array<std::vector<Piece>, kMaxUiLayers> layers;
			std::vector<Piece> open;
		};

		thread_local std::shared_ptr<ThreadRecord> t_record;
		thread_local const void* t_outerCaller = nullptr;
		thread_local UiScope t_uiScope;

		/** @brief The caller to judge: the outer caller a CS detour named, when the call comes from CS's code. */
		const void* EffectiveCaller(const void* a_caller)
		{
			return t_outerCaller && IsOwnCode(a_caller) ? t_outerCaller : a_caller;
		}

		/**
		 * @brief Native mode's D3D11 device for other plugins (SideDevice.h), made on first use for the native backend. Null when
		 * it cannot be made, logged once. Any thread.
		 */
		SideDevice::Backend* Side()
		{
			static const std::unique_ptr<SideDevice::Backend> s_side = [] {
				auto side = ::RenderGraph::Backend::IsD3D12() ? SideDevice::MakeD3D12() : SideDevice::MakeVulkan();
				// Plugins' copies and updates reach the immediate context from their own threads, and the present uses it too.
				if (winrt::com_ptr<ID3D10Multithread> multithread; side && SUCCEEDED(side->immediate->QueryInterface(IID_PPV_ARGS(multithread.put()))))
					multithread->SetMultithreadProtected(TRUE);
				return side;
			}();
			return s_side.get();
		}

		/** @brief Whether this is native mode, where the side device takes other plugins' D3D11 work. */
		bool NativeSide()
		{
			return Native::Requested();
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

		/** @brief The device lists and the overlay are made on: DXVK's own in guest mode, the side device in native mode. */
		ID3D11Device* Device()
		{
			return ::RenderGraph::Mode::Guest() ? globals::d3d::device : SideDeviceOrNull();
		}

		/** @brief The immediate context lists run on. */
		ID3D11DeviceContext* Immediate()
		{
			return ::RenderGraph::Mode::Guest() ? globals::d3d::context : SideImmediateOrNull();
		}

		bool Enabled()
		{
			// Settled once the guest context or the native device exists: no foreign call reaches a handle before it.
			static std::atomic<int> s_enabled{ -1 };
			const int known = s_enabled.load(std::memory_order_acquire);
			if (known >= 0)
				return known == 1;
			if (!GuestContextInstalled() && !Native::Active())
				return false;
			bool on = false;
			if (!Switches::Off("CS_FOREIGN_DRAWS")) {
				if (::RenderGraph::Mode::Guest())
					on = globals::d3d::device != nullptr;
				else if (NativeSide())
					on = Side() != nullptr;
			}
			s_enabled.store(on ? 1 : 0, std::memory_order_release);
			logger::info("[ORG] foreign draws: {}", on ? "other plugins' draws on the engine's context go to deferred contexts and are composited at the present" :
			                                              "off; other plugins' draws on the engine's context are dropped");
			return on;
		}

		/** @brief A staging copy of a side texture with every level, for ReadSideTexture and the watches. Null on failure (logged). */
		winrt::com_ptr<ID3D11Texture2D> MakeStaging(SideDevice::Backend& a_side, const D3D11_TEXTURE2D_DESC& a_desc)
		{
			D3D11_TEXTURE2D_DESC desc = a_desc;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.MiscFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> staging;
			if (FAILED(a_side.device->CreateTexture2D(&desc, nullptr, staging.put()))) {
				logger::warn("[ORG] foreign draws: a side texture ({}x{}, format {}) could not be read: no staging texture", a_desc.Width, a_desc.Height,
					static_cast<int>(a_desc.Format));
				return nullptr;
			}
			Util::SetResourceName(staging.get(), "ForeignDraws::SideTextureReadback");
			return staging;
		}

		/** @brief Whether a texture can be read level by level: one slice, one sample, at least one level. */
		bool Readable(const D3D11_TEXTURE2D_DESC& a_desc)
		{
			return a_desc.ArraySize == 1 && a_desc.SampleDesc.Count == 1 && a_desc.MipLevels != 0;
		}

		/**
		 * @brief Reads every level of a staging texture a copy was recorded into. a_wait false gives up, with a_stillDrawing set, while
		 * the GPU has not finished the copy. False on failure.
		 */
		bool ReadStaging(ID3D11DeviceContext* a_immediate, ID3D11Texture2D* a_staging, const D3D11_TEXTURE2D_DESC& a_desc, bool a_wait,
			SideTextureContents& a_out, bool& a_stillDrawing)
		{
			a_stillDrawing = false;
			a_out = {};
			a_out.desc = a_desc;
			for (UINT level = 0; level < a_desc.MipLevels; ++level) {
				const UINT width = (std::max)(a_desc.Width >> level, 1u);
				const UINT height = (std::max)(a_desc.Height >> level, 1u);
				std::size_t rowPitch = 0, slicePitch = 0;
				if (FAILED(DirectX::ComputePitch(a_desc.Format, width, height, rowPitch, slicePitch)) || rowPitch == 0)
					return false;
				const std::size_t rows = slicePitch / rowPitch;
				D3D11_MAPPED_SUBRESOURCE mapped{};
				const HRESULT hr = a_immediate->Map(a_staging, level, D3D11_MAP_READ, a_wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
				if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
					a_stillDrawing = true;
					return false;
				}
				if (FAILED(hr) || !mapped.pData) {
					logger::warn("[ORG] foreign draws: a side texture ({}x{}, format {}) could not be read: map failed", a_desc.Width, a_desc.Height,
						static_cast<int>(a_desc.Format));
					return false;
				}
				auto& bytes = a_out.levels.emplace_back(slicePitch);
				for (std::size_t row = 0; row < rows; ++row)
					std::memcpy(bytes.data() + row * rowPitch, static_cast<const std::byte*>(mapped.pData) + row * mapped.RowPitch, rowPitch);
				a_immediate->Unmap(a_staging, level);
				a_out.rowPitches.push_back(static_cast<UINT>(rowPitch));
			}
			return true;
		}

		/** @brief One watched side texture (WatchSideTexture). */
		struct SideWatch
		{
			std::uint64_t token = 0;
			winrt::com_ptr<ID3D11Texture2D> texture;
			D3D11_TEXTURE2D_DESC desc{};
			SideContentsCallback onContents;
			winrt::com_ptr<ID3D11Texture2D> staging;
			bool dirty = false;    // written since its last copy into staging
			bool reading = false;  // a copy into staging waits to be read
		};

		struct SideWatches
		{
			// Callbacks run under it, so UnwatchSideTexture returning means no callback of that watch runs any more.
			std::mutex lock;
			std::vector<SideWatch> watches;
			std::atomic<std::uint32_t> count{ 0 };
			std::uint64_t next = 1;
		};

		SideWatches& Watches()
		{
			static SideWatches s_watches;
			return s_watches;
		}

		bool IsWatched(SideWatches& a_watches, const ID3D11Resource* a_resource)
		{
			return std::ranges::any_of(a_watches.watches, [&](const SideWatch& a_watch) { return a_watch.texture.get() == a_resource; });
		}

		/** @brief A write recorded in this thread's open list, kept for the present that runs the list. */
		void NoteListWriteOf(ID3D11Resource* a_resource)
		{
			auto& watches = Watches();
			if (!a_resource || watches.count.load(std::memory_order_acquire) == 0 || !t_record)
				return;
			{
				std::scoped_lock lock(watches.lock);
				if (!IsWatched(watches, a_resource))
					return;
			}
			if (std::ranges::find(t_record->writes, a_resource) == t_record->writes.end())
				t_record->writes.push_back(a_resource);
		}

		/**
		 * @brief Native's present, render thread: hands the contents of finished copies to their callbacks, then copies each texture
		 * written since into its staging texture. A texture written again while its copy waits is copied again into the same
		 * staging texture, so the read gets the newest contents.
		 */
		void RefreshSideWatches()
		{
			auto& watches = Watches();
			if (watches.count.load(std::memory_order_acquire) == 0)
				return;
			auto* side = Side();
			if (!side)
				return;
			auto* immediate = side->immediate.get();
			std::scoped_lock lock(watches.lock);
			bool copied = false;
			for (auto& watch : watches.watches) {
				if (watch.reading && !watch.dirty) {
					SideTextureContents contents;
					bool stillDrawing = false;
					if (ReadStaging(immediate, watch.staging.get(), watch.desc, false, contents, stillDrawing)) {
						watch.reading = false;
						watch.onContents(contents);
					} else if (!stillDrawing)
						watch.reading = false;
				}
				if (watch.dirty) {
					if (!watch.staging)
						watch.staging = MakeStaging(*side, watch.desc);
					if (!watch.staging) {
						watch.dirty = false;
						continue;
					}
					immediate->CopyResource(watch.staging.get(), watch.texture.get());
					watch.dirty = false;
					watch.reading = true;
					copied = true;
				}
			}
			if (copied)
				immediate->Flush();
		}

		// Private data every overlay texture carries. A plugin may keep its own view of one that a resize replaced (IsOverlay).
		constexpr GUID kOverlayTag{ 0x6d0c6f1b, 0x3a55, 0x4d0e, { 0x9b, 0x1e, 0x52, 0x7a, 0x0f, 0x8c, 0x41, 0xd3 } };

		/** @brief The overlay at the swap chain's size, made or remade under the overlay lock. False when it cannot be made. */
		bool EnsureOverlay(Overlay& a_overlay, UINT a_width, UINT a_height)
		{
			if (a_overlay.rtv && a_overlay.width == a_width && a_overlay.height == a_height)
				return true;
			if (!a_width || !a_height)
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_width;
			desc.Height = a_height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11RenderTargetView> rtv;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(Device()->CreateTexture2D(&desc, nullptr, texture.put())) || FAILED(Device()->CreateRenderTargetView(texture.get(), nullptr, rtv.put())) ||
				FAILED(Device()->CreateShaderResourceView(texture.get(), nullptr, srv.put()))) {
				logger::warn("[ORG] foreign draws: the {}x{} overlay target could not be made", a_width, a_height);
				return false;
			}
			const std::uint32_t tag = 1;
			if (FAILED(texture->SetPrivateData(kOverlayTag, sizeof(tag), &tag)))
				return false;
			Util::SetResourceName(texture.get(), "ForeignDraws::Overlay");
			Util::SetResourceName(rtv.get(), "ForeignDraws::Overlay RTV");
			Util::SetResourceName(srv.get(), "ForeignDraws::Overlay SRV");
			// Plugins get the texture as the back buffer and the view as the bound target.
			AdoptSideObject(texture.get());
			AdoptSideObject(rtv.get());
			a_overlay.texture = std::move(texture);
			a_overlay.rtv = std::move(rtv);
			a_overlay.srv = std::move(srv);
			a_overlay.width = a_width;
			a_overlay.height = a_height;
			logger::info("[ORG] foreign draws: overlay target {}x{}", a_width, a_height);
			return true;
		}

		/**
		 * @brief The overlay's render target view, at the swap chain's size. Null when it cannot be made. In native mode a resize
		 * remakes the overlay here; guest mode's composite does it from the back buffer it draws on. Lists recorded before keep the
		 * old texture alive and draw on it, so what they draw is not shown.
		 */
		winrt::com_ptr<ID3D11RenderTargetView> OverlayTarget(D3D11_VIEWPORT& a_viewport)
		{
			auto& overlay = GetState().overlay;
			std::lock_guard guard(overlay.lock);
			if ((!overlay.rtv || NativeSide()) && globals::d3d::swapChain) {
				DXGI_SWAP_CHAIN_DESC desc{};
				if (SUCCEEDED(globals::d3d::swapChain->GetDesc(&desc)))
					EnsureOverlay(overlay, desc.BufferDesc.Width, desc.BufferDesc.Height);
			}
			a_viewport = { 0.0f, 0.0f, static_cast<float>(overlay.width), static_cast<float>(overlay.height), 0.0f, 1.0f };
			return overlay.rtv;
		}

		/** @brief A list's start: the overlay as the render target, over its whole extent. */
		void BindOverlay(ID3D11DeviceContext* a_context)
		{
			D3D11_VIEWPORT viewport{};
			const auto rtv = OverlayTarget(viewport);
			ID3D11RenderTargetView* views[] = { rtv.get() };
			a_context->OMSetRenderTargets(1, views, nullptr);
			a_context->RSSetViewports(1, &viewport);
		}

		/**
		 * @brief a_blend as the overlay needs it. A back buffer's alpha is never read, so a plugin's blend may leave it alone or write
		 * anything there, but the overlay is laid over the frame by its alpha: colour blended by the source's alpha has to add its
		 * coverage (ONE, INV_SRC_ALPHA), or it is transparent. Immersive Equipment Displays' ImGui writes a * (1 - a), which gives an
		 * opaque window an alpha of zero. Returns a_blend itself when it already adds coverage or does not layer colour that way.
		 */
		winrt::com_ptr<ID3D11BlendState> WithCoverage(const winrt::com_ptr<ID3D11BlendState>& a_blend)
		{
			if (!a_blend)
				return a_blend;
			static std::mutex s_lock;
			static std::vector<std::pair<winrt::com_ptr<ID3D11BlendState>, winrt::com_ptr<ID3D11BlendState>>> s_made;  // D3D11 shares equal states, so few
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
				if (SUCCEEDED(Device()->CreateBlendState(&desc, state.put())))
					made = std::move(state);
			}
			s_made.emplace_back(a_blend, made);
			return made;
		}

		/** @brief Binds the plugin's blend for the target bound now: plugins bind the two in either order. */
		void ApplyBlend(ID3D11DeviceContext* a_context, const ThreadRecord& a_record)
		{
			a_context->OMSetBlendState((a_record.onOverlay ? WithCoverage(a_record.blend) : a_record.blend).get(), a_record.blendFactor.data(), a_record.sampleMask);
		}

		/** @brief The state a list starts with, after FinishCommandList or ClearState. */
		void ResetBlend(ThreadRecord& a_record)
		{
			a_record.blend = nullptr;
			a_record.blendFactor.fill(1.0f);
			a_record.sampleMask = 0xffffffffu;
			a_record.onOverlay = true;
			a_record.overlayTarget = true;
			a_record.ownTarget = a_record.ownViews = a_record.streamOutput = false;
		}

		/** @brief Moves what a_record's open list holds into a_out, which has its finished list, and starts the next one's. */
		void TakeOpen(ThreadRecord& a_record, Piece& a_out)
		{
			a_out.writes = std::exchange(a_record.writes, {});
			a_out.readbacks = std::exchange(a_record.readbacks, {});
			a_out.order = NextOrder();
			a_out.bytes = kListBytes + std::exchange(a_record.bytes, 0);
			a_out.once = std::exchange(a_record.once, false);
			a_out.overlay = std::exchange(a_record.overlay, false);
			a_out.keep = std::exchange(a_record.keep, false);
			if (!NativeSide())
				// Guest mode has one piece per list, which runs again as it is and always runs when it was replaced.
				a_out.overlay = a_out.keep = true;
			if (a_out.once) {
				a_record.onceWaiting->fetch_add(1, std::memory_order_acq_rel);
				a_out.waiting = std::shared_ptr<void>(static_cast<void*>(nullptr), [count = a_record.onceWaiting](void*) { count->fetch_sub(1, std::memory_order_acq_rel); });
			}
			a_record.touched = false;
			a_record.drew = false;
			a_record.dispatched = false;
		}

		/**
		 * @brief Ends a_record's open list when it drew or dispatched since its last cut, into a_out. TRUE keeps the list's binds on the
		 * deferred context, so the plugin's next calls record with the state it set, as they would on one context. The mirrors stay with
		 * the open list too, since a view the plugin bound may still be read by its next draws. False when there is nothing to cut, a map
		 * is open (a list cannot end with one), or it binds a null object (PoisonList); the list then stays open.
		 */
		bool CutDrawnList(ThreadRecord& a_record, Piece& a_out)
		{
			if (!a_record.context || !(a_record.drew || a_record.dispatched) || a_record.poisoned || !a_record.maps.empty())
				return false;
			winrt::com_ptr<ID3D11CommandList> list;
			if (FAILED(a_record.context->FinishCommandList(TRUE, list.put())))
				return false;
			a_out.list = std::move(list);
			a_out.mirrors = a_record.mirrors;
			TakeOpen(a_record, a_out);
			return true;
		}

		/** @brief Cuts a_record's open list, if it can be, into the pieces of its frame or of the UI layer being recorded. */
		void CutPiece(ThreadRecord& a_record)
		{
			if (Piece piece; CutDrawnList(a_record, piece))
				(t_uiScope.depth > 0 ? t_uiScope.open : a_record.pieces).push_back(std::move(piece));
		}

		/**
		 * @brief Native mode, before a call that writes the plugin's own resources (a_once) or the overlay (a_overlay) goes into the open
		 * list. A list that holds the other kind ends first, so each piece can follow its own rule. With a map open it can't end, and
		 * the one piece is then of both kinds.
		 */
		void NoteWork(ThreadRecord& a_record, bool a_once, bool a_overlay)
		{
			if ((a_record.once || a_record.overlay) && (a_record.once != a_once || a_record.overlay != a_overlay))
				CutPiece(a_record);
			a_record.touched = true;
			a_record.once |= a_once;
			a_record.overlay |= a_overlay;
		}

		/** @brief NoteWork for a clear or copy into the plugin's own resources, which makes the list worth running as a draw does. */
		void NoteOwnWrite(ThreadRecord& a_record)
		{
			NoteWork(a_record, true, false);
			a_record.drew = true;
		}

		/** @brief The open list reads a_mirror. */
		void UseMirror(ThreadRecord* a_record, const EngineMirrors::MirrorPtr& a_mirror)
		{
			if (!a_mirror || !a_record)
				return;
			EngineMirrors::AddUnique(a_record->mirrors, a_mirror);
			EngineMirrors::Want(a_mirror);
		}

		/** @brief Whether a_view is on the overlay, or on one a resize replaced: a plugin that made its own view keeps the old texture. */
		bool IsOverlay(ID3D11RenderTargetView* a_view)
		{
			if (!a_view)
				return false;
			winrt::com_ptr<ID3D11Resource> resource;
			a_view->GetResource(resource.put());
			std::uint32_t tag = 0;
			UINT size = sizeof(tag);
			return resource && SUCCEEDED(resource->GetPrivateData(kOverlayTag, &size, &tag)) && size == sizeof(tag);
		}

		ThreadRecord* Record()
		{
			if (t_record)
				return t_record->context ? t_record.get() : nullptr;
			auto record = std::make_shared<ThreadRecord>();
			if (FAILED(Device()->CreateDeferredContext(0, record->context.put())) || !record->context) {
				logger::warn("[ORG] foreign draws: thread {} has no deferred context; its draws are dropped", ::GetCurrentThreadId());
				record->context = nullptr;
			} else {
				BindOverlay(record->context.get());
				{
					std::lock_guard guard(GetState().lock);
					GetState().threads.push_back(record);
				}
				// Marks the record at the thread's exit. TakeLists drops it, and with it the deferred context, once its lists ran.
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
			if (!a_resource || IsHandle(a_resource))
				return false;
			D3D11_RESOURCE_DIMENSION dimension{};
			a_resource->GetType(&dimension);
			if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
				D3D11_BUFFER_DESC desc{};
				static_cast<ID3D11Buffer*>(a_resource)->GetDesc(&desc);
				return desc.Usage == D3D11_USAGE_DYNAMIC;
			}
			if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
				D3D11_TEXTURE2D_DESC desc{};
				static_cast<ID3D11Texture2D*>(a_resource)->GetDesc(&desc);
				return desc.Usage == D3D11_USAGE_DYNAMIC;
			}
			return false;
		}

		/** @brief The memory a map of a dynamic buffer or texture gave out. */
		std::size_t MappedBytes(ID3D11Resource* a_resource, const D3D11_MAPPED_SUBRESOURCE* a_mapped)
		{
			D3D11_RESOURCE_DIMENSION dimension{};
			a_resource->GetType(&dimension);
			if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
				D3D11_BUFFER_DESC desc{};
				static_cast<ID3D11Buffer*>(a_resource)->GetDesc(&desc);
				return desc.ByteWidth;
			}
			if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D || !a_mapped)
				return 0;
			D3D11_TEXTURE2D_DESC desc{};
			static_cast<ID3D11Texture2D*>(a_resource)->GetDesc(&desc);
			return std::size_t(a_mapped->RowPitch) * desc.Height;
		}

		bool EnsureComposer(Composer& a_composer)
		{
			if (a_composer.tried)
				return a_composer.ps != nullptr;
			a_composer.tried = true;
			// The overlay holds premultiplied colour (ImGui's blend writes colour times alpha and alpha over cleared black). Mode 0: an
			// SDR back buffer takes it as it is. Mode 1: HDR10, the sRGB colour linearised, scaled to the UI's nits, BT.709 to BT.2020,
			// PQ encoded. Mode 2: scRGB, linear with 1.0 at 80 nits. Blended over the back buffer with ONE / INV_SRC_ALPHA. Mode 3: native
			// mode's copy for CS's ImGui pass, straight alpha (colour divided by alpha), written without blending: ImGui's SRC_ALPHA /
			// INV_SRC_ALPHA blend then gives back the premultiplied result.
			static constexpr std::string_view kSource = R"(
Texture2D<float4> Overlay : register(t0);
cbuffer Constants : register(b0) { uint Mode; float Nits; float2 Padding; };
float4 VSMain(uint id : SV_VertexID) : SV_Position
{
	float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float3 SrgbToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 Pq(float3 nits)
{
	float3 y = pow(saturate(nits / 10000.0), 0.1593017578125);
	return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}
float4 PSMain(float4 pos : SV_Position) : SV_Target
{
	float4 c = Overlay.Load(int3(pos.xy, 0));
	if (Mode == 0)
		return c;
	float a = c.a;
	float3 straight = a > 0.0 ? c.rgb / a : 0.0;
	if (Mode == 3)
		return float4(saturate(straight), a);
	float3 nits = SrgbToLinear(saturate(straight)) * Nits;
	if (Mode == 1) {
		const float3x3 toBt2020 = { 0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956 };
		return float4(Pq(mul(toBt2020, nits)) * a, a);
	}
	return float4(nits / 80.0 * a, a);
}
)";
			winrt::com_ptr<ID3DBlob> vsBlob, psBlob, errors;
			if (FAILED(D3DCompile(kSource.data(), kSource.size(), "ForeignDrawsComposite.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, vsBlob.put(), errors.put())) ||
				FAILED(D3DCompile(kSource.data(), kSource.size(), "ForeignDrawsComposite.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, psBlob.put(), errors.put()))) {
				logger::warn("[ORG] foreign draws: the composite shader did not compile ({}); other plugins' overlays are not shown",
					errors ? std::string_view(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : std::string_view("no message"));
				return false;
			}
			auto* device = Device();
			D3D11_BLEND_DESC blend{};
			blend.RenderTarget[0].BlendEnable = TRUE;
			blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
			blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
			blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
			blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
			blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
			blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
			blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
			D3D11_DEPTH_STENCIL_DESC depth{};
			depth.DepthEnable = FALSE;
			depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
			depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
			D3D11_RASTERIZER_DESC raster{};
			raster.FillMode = D3D11_FILL_SOLID;
			raster.CullMode = D3D11_CULL_NONE;
			raster.DepthClipEnable = TRUE;
			D3D11_BUFFER_DESC constants{};
			constants.ByteWidth = 16;
			constants.Usage = D3D11_USAGE_DEFAULT;
			constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, a_composer.vs.put())) ||
				FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, a_composer.ps.put())) ||
				FAILED(device->CreateBlendState(&blend, a_composer.blend.put())) || FAILED(device->CreateDepthStencilState(&depth, a_composer.depth.put())) ||
				FAILED(device->CreateRasterizerState(&raster, a_composer.raster.put())) || FAILED(device->CreateBuffer(&constants, nullptr, a_composer.constants.put())) ||
				FAILED(device->CreateDeferredContext(0, a_composer.context.put()))) {
				logger::warn("[ORG] foreign draws: the composite's objects could not be made; other plugins' overlays are not shown");
				a_composer.ps = nullptr;
				return false;
			}
			Util::SetResourceName(a_composer.vs.get(), "ForeignDraws::Composite VS");
			Util::SetResourceName(a_composer.ps.get(), "ForeignDraws::Composite PS");
			Util::SetResourceName(a_composer.blend.get(), "ForeignDraws::Composite Blend");
			Util::SetResourceName(a_composer.depth.get(), "ForeignDraws::Composite Depth");
			Util::SetResourceName(a_composer.raster.get(), "ForeignDraws::Composite Raster");
			Util::SetResourceName(a_composer.constants.get(), "ForeignDraws::Composite Constants");
			return true;
		}
	}

	OuterCaller::OuterCaller(const void* a_caller) noexcept :
		previous(t_outerCaller)
	{
		// Chained CS detours: an inner one is called by the outer one, so the caller the outer one named stays. A caller inside
		// another plugin's patch of a handle slot is judged by the patch's caller (ThroughPatches).
		if (!previous || !IsOwnCode(a_caller))
			t_outerCaller = Detail::ThroughPatches(a_caller);
	}

	OuterCaller::~OuterCaller() { t_outerCaller = previous; }

	const void* JudgedCaller(const void* a_caller) { return EffectiveCaller(a_caller); }

	bool IsForeign(const void* a_caller)
	{
		a_caller = EffectiveCaller(a_caller);
		return !IsGameCode(a_caller) && !IsOwnCode(a_caller) && Enabled();
	}

	bool OuterIsForeign()
	{
		return t_outerCaller && !IsGameCode(t_outerCaller) && !IsOwnCode(t_outerCaller) && Enabled();
	}

	namespace
	{
		/** @brief The calling thread's record when a call from a_caller is another plugin's, else null. */
		ThreadRecord* RecordFor(const void* a_caller)
		{
			a_caller = EffectiveCaller(a_caller);
			if (IsGameCode(a_caller) || IsOwnCode(a_caller) || !Enabled())
				return nullptr;
			auto* record = Record();
			if (record && record->firstCaller.empty()) {
				record->firstCaller = DescribeCaller(a_caller);
				logger::info("[ORG] foreign draws: thread {} records {} on the engine's context into a deferred context", ::GetCurrentThreadId(), record->firstCaller);
			}
			return record;
		}
	}

	ID3D11DeviceContext* Reader(const void* a_caller, bool a_inGuest)
	{
		if (!a_inGuest && !NativeSide())
			return nullptr;
		auto* const record = RecordFor(a_caller);
		return record ? record->context.get() : nullptr;
	}

	ID3D11DeviceContext* For(const void* a_caller, bool a_draws, bool a_dispatches)
	{
		auto* const record = RecordFor(a_caller);
		if (!record)
			return nullptr;
		record->touched = true;
		if (!NativeSide()) {
			// Guest mode runs compute with the draws at the present.
			record->drew |= a_draws || a_dispatches;
			record->dispatched |= a_dispatches;
			return record->context.get();
		}
		if (a_draws) {
			const bool own = record->ownTarget || record->ownViews || record->streamOutput;
			NoteWork(*record, own, record->overlayTarget || !own);
			record->drew = true;
		} else if (a_dispatches) {
			NoteWork(*record, true, false);
			record->dispatched = true;
		}
		record->bytes += kCallBytes;
		return record->context.get();
	}

	void RunCompute()
	{
		auto* record = t_record.get();
		if (!record || !record->dispatched || !record->context || !NativeSide())
			return;
		// A list with draws or recorded copies runs at the present, and so does compute after work that still waits for one. A list cannot
		// end with a map open, nor run now while it reads engine textures through mirrors, which only the present refreshes.
		if (record->drew || !record->maps.empty() || !record->mirrors.empty() || record->onceWaiting->load(std::memory_order_acquire) != 0)
			return;
		auto* const side = Side();
		if (!side)
			return;
		// TRUE keeps the list's binds on the deferred context, so the calls after it record with the state the plugin set.
		winrt::com_ptr<ID3D11CommandList> list;
		if (FAILED(record->context->FinishCommandList(TRUE, list.put())))
			return;
		const bool poisoned = std::exchange(record->poisoned, false);
		record->touched = false;
		record->dispatched = false;
		record->once = record->keep = false;
		record->bytes = 0;
		if (poisoned)
			return;
		side->immediate->ExecuteCommandList(list.get(), TRUE);
		for (auto* written : std::exchange(record->writes, {}))
			NoteSideWrite(written);
		record->ranCompute = true;
	}

	OrderedWork::OrderedWork(const void* a_caller, ID3D11Resource* a_destination, ID3D11Resource* a_source) :
		source(a_source), destination(a_destination)
	{
		auto* const side = Side();
		// A mirror stands for its engine texture, which plugins can read and not write.
		if (!side || (a_destination && (IsHandle(a_destination) || EngineMirrors::OfTexture(a_destination))))
			return;
		EngineMirrors::MirrorPtr mirror;
		if (a_source && IsHandle(a_source)) {
			source = EngineMirrors::Texture(*side, a_source, mirror);
			if (!source)
				return;
		} else
			mirror = EngineMirrors::OfTexture(a_source);
		RunCompute();
		auto* record = t_record.get();
		// A list with a null object bound is dropped, so work the plugin did on its own objects doesn't go into it.
		const bool waits = record && !record->poisoned && (record->once || record->onceWaiting->load(std::memory_order_acquire) != 0);
		if (!mirror && !waits) {
			context = side->immediate.get();
			return;
		}
		record = RecordFor(a_caller);
		if (!record)
			return;
		NoteOwnWrite(*record);
		UseMirror(record, mirror);
		record->bytes += kCallBytes;
		if (auto write = Readbacks::Recorded(*side, a_destination); write.readback)
			record->readbacks.push_back(std::move(write));
		NoteListWriteOf(a_destination);
		context = record->context.get();
		recorded = true;
	}

	OrderedWork::~OrderedWork()
	{
		if (!context || recorded)
			return;
		NoteSideWrite(destination);
		Readbacks::WrittenAtOnce(destination);
	}

	void OrderedWork::Update(UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch, UINT a_depthPitch) const
	{
		if (!recorded || !destination || !a_data)
			return context->UpdateSubresource(destination, a_subresource, a_box, a_data, a_rowPitch, a_depthPitch);
		D3D11_RESOURCE_DIMENSION dimension{};
		destination->GetType(&dimension);
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::size_t bytes = 0;
		switch (dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			{
				D3D11_BUFFER_DESC desc{};
				static_cast<ID3D11Buffer*>(destination)->GetDesc(&desc);
				bytes = desc.ByteWidth;
				break;
			}
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			{
				D3D11_TEXTURE1D_DESC desc{};
				static_cast<ID3D11Texture1D*>(destination)->GetDesc(&desc);
				format = desc.Format;
				bytes = a_rowPitch;
				break;
			}
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			{
				D3D11_TEXTURE2D_DESC desc{};
				static_cast<ID3D11Texture2D*>(destination)->GetDesc(&desc);
				format = desc.Format;
				bytes = std::size_t(a_rowPitch) * (a_box ? a_box->bottom - a_box->top : desc.Height);
				break;
			}
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			{
				D3D11_TEXTURE3D_DESC desc{};
				static_cast<ID3D11Texture3D*>(destination)->GetDesc(&desc);
				format = desc.Format;
				bytes = std::size_t(a_depthPitch) * (a_box ? a_box->back - a_box->front : desc.Depth);
				break;
			}
		default:
			break;
		}
		if (t_record)
			t_record->bytes += bytes;
		// Where the driver has no command lists of its own, D3D11's deferred contexts add the box's offset to the data's address too
		// (UpdateSubresource's documentation), so it is taken off first.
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
		/** @brief The targets a plugin binds, as its list takes them. */
		struct ListTargets
		{
			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> views{};
			UINT count = 0;
			ID3D11DepthStencilView* depth = nullptr;
			winrt::com_ptr<ID3D11RenderTargetView> overlay;  // held until the bind holds it
			bool own = false;                                // one of the plugin's own is among them, or its depth is alone
		};

		void ResolveTargets(ListTargets& a_out, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth)
		{
			a_out.count = (std::min)(a_count, static_cast<UINT>(a_out.views.size()));
			D3D11_VIEWPORT viewport{};
			for (UINT i = 0; i < a_out.count && a_views; ++i) {
				// A handle stands for an engine target. A plugin's own view of the back buffer may be of an overlay a resize replaced.
				if (a_views[i] && (IsHandle(a_views[i]) || IsOverlay(a_views[i]))) {
					if (!a_out.overlay)
						a_out.overlay = OverlayTarget(viewport);
					a_out.views[i] = a_out.overlay.get();
				} else {
					a_out.views[i] = a_views[i];
					a_out.own |= a_views[i] != nullptr;
					NoteListWrite(a_views[i]);
				}
			}
			ID3D11DepthStencilView* depth = a_depth;
			if (a_depth && NativeSide()) {
				EngineMirrors::MirrorPtr used = IsHandle(a_depth) ? nullptr : EngineMirrors::UsedBy(a_depth);
				if (IsHandle(a_depth))
					depth = Side() ? EngineMirrors::DepthStencil(*Side(), a_depth, used) : nullptr;
				UseMirror(t_record.get(), used);
			} else if (a_depth && IsHandle(a_depth))
				depth = nullptr;
			a_out.depth = depth;
			if (!a_out.own && !a_out.overlay)
				a_out.own = depth != nullptr;
		}

		/** @brief After a bind of a_targets: what draws write from now on, and the plugin's blend as render target 0 needs it. */
		void TargetsBound(ID3D11DeviceContext* a_context, const ListTargets& a_targets)
		{
			auto* const record = t_record.get();
			if (!record)
				return;
			record->overlayTarget = a_targets.overlay != nullptr;
			record->ownTarget = a_targets.own;
			if (const bool onOverlay = IsOverlay(a_targets.views[0]); std::exchange(record->onOverlay, onOverlay) != onOverlay && record->blend)
				ApplyBlend(a_context, *record);
		}
	}

	void SetRenderTargets(ID3D11DeviceContext* a_context, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth)
	{
		ListTargets targets;
		ResolveTargets(targets, a_count, a_views, a_depth);
		a_context->OMSetRenderTargets(targets.count, a_views ? targets.views.data() : nullptr, targets.depth);
		TargetsBound(a_context, targets);
		if (t_record)
			t_record->ownViews = false;
	}

	void SetRenderTargetsAndViews(ID3D11DeviceContext* a_context, UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth,
		UINT a_uavStart, UINT a_uavCount, ID3D11UnorderedAccessView* const* a_uavs, const UINT* a_initialCounts)
	{
		if (a_uavs && a_uavCount != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
			for (UINT i = 0; i < a_uavCount && i < D3D11_1_UAV_SLOT_COUNT; ++i)
				NoteListWrite(a_uavs[i]);
		if (t_record && a_uavCount != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
			t_record->ownViews = a_uavs && std::any_of(a_uavs, a_uavs + (std::min)(a_uavCount, static_cast<UINT>(D3D11_1_UAV_SLOT_COUNT)), [](const auto* a_view) { return a_view != nullptr; });
		if (a_count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
			return a_context->OMSetRenderTargetsAndUnorderedAccessViews(a_count, nullptr, nullptr, a_uavStart, a_uavCount, a_uavs, a_initialCounts);
		ListTargets targets;
		ResolveTargets(targets, a_count, a_views, a_depth);
		a_context->OMSetRenderTargetsAndUnorderedAccessViews(targets.count, a_views ? targets.views.data() : nullptr, targets.depth, a_uavStart, a_uavCount, a_uavs,
			a_initialCounts);
		TargetsBound(a_context, targets);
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
		if (auto* const record = t_record.get()) {
			ResetBlend(*record);
			record->onOverlay = false;
			record->overlayTarget = false;
		}
	}

	void NoteClear(ID3D11RenderTargetView* a_view)
	{
		auto* const record = t_record.get();
		if (!record || !NativeSide())
			return;
		if (!IsOverlay(a_view))
			NoteOwnWrite(*record);
		else if (record->once && !record->overlay) {
			// The clear alone shows nothing, so it doesn't make the next list one that draws on the overlay.
			CutPiece(*record);
			record->touched = true;
		}
	}

	void NoteClear(ID3D11UnorderedAccessView*)
	{
		if (auto* const record = t_record.get(); record && NativeSide())
			NoteOwnWrite(*record);
	}

	void NoteKept()
	{
		if (auto* const record = t_record.get())
			record->keep = true;
	}

	void NoteStreamOutput(bool a_bound)
	{
		if (auto* const record = t_record.get())
			record->streamOutput = a_bound;
	}

	void ClearState(ID3D11DeviceContext* a_context)
	{
		a_context->ClearState();
		BindOverlay(a_context);
		if (auto* const record = t_record.get())
			ResetBlend(*record);
	}

	bool Map(const void* a_caller, ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out,
		HRESULT& a_result)
	{
		a_caller = EffectiveCaller(a_caller);
		if (IsGameCode(a_caller) || IsOwnCode(a_caller) || !Enabled())
			return false;
		if (a_type == D3D11_MAP_READ && NativeSide()) {
			auto* const side = Side();
			return side && !IsHandle(a_resource) && Readbacks::Map(*side, a_caller, a_resource, a_subresource, a_type, a_flags, a_out, a_result);
		}
		if ((a_type != D3D11_MAP_WRITE_DISCARD && a_type != D3D11_MAP_WRITE_NO_OVERWRITE) || !OwnDynamic(a_resource))
			return false;
		auto* record = Record();
		if (!record)
			return false;
		a_result = record->context->Map(a_resource, a_subresource, a_type, a_flags, a_out);
		// A deferred context takes a no-overwrite map only after a discard in the same list. The plugin sees one context and may have
		// discarded in a list cut since, or a frame ago. It appends, and its draws read what they appended, so new memory serves.
		if (FAILED(a_result) && a_type == D3D11_MAP_WRITE_NO_OVERWRITE && NativeSide())
			a_result = record->context->Map(a_resource, a_subresource, a_type = D3D11_MAP_WRITE_DISCARD, a_flags, a_out);
		if (SUCCEEDED(a_result)) {
			record->touched = true;
			record->keep = true;
			if (a_type == D3D11_MAP_WRITE_DISCARD)
				record->bytes += MappedBytes(a_resource, a_out);
			record->maps.emplace_back(a_resource, a_subresource);
		}
		return true;
	}

	bool Unmap(ID3D11Resource* a_resource, UINT a_subresource)
	{
		if (NativeSide() && a_resource && !IsHandle(a_resource) && Enabled())
			if (auto* const side = Side(); side && Readbacks::Unmap(*side, a_resource, a_subresource))
				return true;
		auto* record = t_record.get();
		if (!record || record->maps.empty())
			return false;
		const auto open = std::ranges::find(record->maps, std::pair{ a_resource, a_subresource });
		if (open == record->maps.end())
			return false;
		record->maps.erase(open);
		record->context->Unmap(a_resource, a_subresource);
		NoteListWriteOf(a_resource);
		return true;
	}

	void BeginUiLayers()
	{
		auto& scope = t_uiScope;
		if (scope.depth++ > 0)
			return;
		scope.cut = 0;
		// The thread's draws before the scope stay the top overlay's: they are not under the movies.
		auto* record = t_record.get();
		if (Piece piece; record && record->drew && CutDrawnList(*record, piece))
			record->pieces.push_back(std::move(piece));
	}

	int CutUiLayer()
	{
		auto& scope = t_uiScope;
		auto* record = t_record.get();
		if (scope.depth == 0 || !record || scope.cut >= kMaxUiLayers)
			return -1;
		if (Piece piece; record->drew && CutDrawnList(*record, piece))
			scope.open.push_back(std::move(piece));
		else if (record->drew)
			return -1;
		// Pieces that only write the plugin's own resources go with the draws after them.
		if (!DrawsOverlay(scope.open))
			return -1;
		const int index = scope.cut++;
		scope.layers[index] = std::exchange(scope.open, {});
		static std::once_flag s_logged;
		std::call_once(s_logged, [&] {
			logger::info("[ORG] foreign draws: {} draws inside a menu's display on thread {}; its draws go under the movies displayed after them", record->firstCaller,
				::GetCurrentThreadId());
		});
		return index;
	}

	void EndUiLayers()
	{
		auto& scope = t_uiScope;
		if (scope.depth == 0 || --scope.depth > 0)
			return;
		auto* const record = t_record.get();
		if (record)
			std::ranges::move(scope.open, std::back_inserter(record->pieces));
		scope.open.clear();
		auto& published = PublishedUiLayers();
		const auto thread = ::GetCurrentThreadId();
		std::lock_guard guard(published.lock);
		// A scope on another thread that cut nothing (a UI producer no plugin draws in) leaves the layers alone.
		if (scope.cut == 0 && published.thread != thread)
			return;
		for (int i = 0; i < kMaxUiLayers; ++i)
			published.Replace(i, i < scope.cut ? std::exchange(scope.layers[i], {}) : std::vector<Piece>{});
		published.published = Clock::now();
		published.thread = thread;
		scope.cut = 0;
		if (record)
			published.plugin = record->firstCaller;
		LimitWaiting(published.owed, nullptr, published.dropped, published.plugin);
	}

	void EndThreadFrame()
	{
		auto* record = t_record.get();
		if (!record || !record->context)
			return;
		// The thread's compute runs at its boundary at the latest, once, and goes to the GPU with the copies that read its results, as
		// the game's present would have sent it. Its next readback then finds the step done a frame later, at every frame.
		RunCompute();
		if (std::exchange(record->ranCompute, false))
			if (auto* const side = Side())
				side->immediate->Flush();
		// A list cannot end with a map open; the thread's next boundary ends it.
		if (!record->maps.empty())
			return;
		winrt::com_ptr<ID3D11CommandList> list;
		if (record->touched) {
			if (FAILED(record->context->FinishCommandList(FALSE, list.put())))
				list = nullptr;
			BindOverlay(record->context.get());
			ResetBlend(*record);
		}
		// Compute RunCompute could not run (a map or mirror open) runs at the present as a draw list does.
		bool drew = (record->drew || record->dispatched) && list;
		const bool update = list && !drew && !record->poisoned;
		if (record->poisoned && drew) {
			static std::once_flag s_logged;
			std::call_once(s_logged, [&] {
				logger::warn("[ORG] foreign draws: {} draws with objects it made on the engine's device before the side device existed; its lists are dropped",
					record->firstCaller);
			});
			drew = false;
		}
		record->poisoned = false;
		// Every piece keeps its mirrors: a list without a draw may still copy from one.
		auto mirrors = std::exchange(record->mirrors, {});
		Piece last;
		last.list = std::move(list);
		last.mirrors = std::move(mirrors);
		TakeOpen(*record, last);
		// The pieces cut before run first, in the order the plugin made them.
		auto pieces = std::exchange(record->pieces, {});
		if (drew)
			pieces.push_back(std::move(last));
		else if (!update)
			Readbacks::Done(last.readbacks);  // the list is dropped
		std::lock_guard guard(record->lock);
		record->boundary = Clock::now();
		const bool waiting = Waiting(record->latest);
		if (update) {
			// Its maps land after those of the draws before it, so it follows them while they have not run.
			last.keep = true;
			auto& to = !pieces.empty() ? pieces : waiting ? record->latest : record->owed;
			to.push_back(std::move(last));
		}
		const bool unshown = std::ranges::any_of(record->latest, [](const Piece& a_piece) { return a_piece.overlay && !a_piece.ran; });
		if (unshown && !pieces.empty() && !DrawsOverlay(pieces))
			// Work without a draw on the overlay doesn't replace an overlay that was never shown.
			std::ranges::move(pieces, std::back_inserter(record->latest));
		else if (!pieces.empty()) {
			Owe(std::move(record->latest), record->owed);
			record->latest = std::move(pieces);
		} else if (!waiting)
			record->latest.clear();
		LimitWaiting(record->owed, &record->latest, record->dropped, record->firstCaller);
	}

	namespace
	{
		/** @brief One thread's last frame, as a present found it. */
		struct ThreadFrame
		{
			std::shared_ptr<ThreadRecord> thread;
			std::vector<Piece> pieces;
			std::uint64_t order = 0;  // the last piece's
		};

		/** @brief What a present has to run. */
		struct PresentLists
		{
			std::vector<Piece> owed;                              // once, first, in the order they were cut
			std::vector<ThreadFrame> frames;                      // the top overlay's
			std::array<std::vector<Piece>, kMaxUiLayers> layers;  // the UI layers'; a layer not cut has none
		};

		/** @brief The presenting thread: takes every thread's lists and the UI layers. Lists whose thread stopped reaching boundaries go (kStaleList). */
		PresentLists TakeLists()
		{
			PresentLists out;
			const auto take = [&](std::vector<Piece>& a_from) {
				std::ranges::move(a_from, std::back_inserter(out.owed));
				a_from.clear();
			};
			const auto now = Clock::now();
			std::vector<std::shared_ptr<ThreadRecord>> ended;  // released after the lock
			{
				auto& state = GetState();
				std::lock_guard guard(state.lock);
				std::erase_if(state.threads, [&](const std::shared_ptr<ThreadRecord>& a_thread) {
					if (!a_thread->ended.load(std::memory_order_acquire))
						return false;
					{
						std::lock_guard threadGuard(a_thread->lock);
						if (!a_thread->owed.empty() || !a_thread->latest.empty())
							return false;
					}
					ended.push_back(a_thread);
					return true;
				});
				for (auto& thread : state.threads) {
					std::lock_guard threadGuard(thread->lock);
					if (!thread->latest.empty() && now - thread->boundary > kStaleList)
						Owe(std::move(thread->latest), thread->owed);
					take(thread->owed);
					ReportDropped(thread->dropped, thread->firstCaller);
					if (!thread->latest.empty())
						out.frames.push_back({ thread, thread->latest, thread->latest.back().order });
				}
			}
			{
				auto& published = PublishedUiLayers();
				std::lock_guard guard(published.lock);
				if (now - published.published > kStaleList)
					for (int i = 0; i < kMaxUiLayers; ++i)
						published.Replace(i, {});
				take(published.owed);
				ReportDropped(published.dropped, published.plugin);
				out.layers = published.layers;
			}
			std::ranges::sort(out.owed, {}, &Piece::order);
			return out;
		}

		/** @brief Claim for a thread's frame. */
		bool ClaimFrame(const ThreadFrame& a_frame)
		{
			std::lock_guard guard(a_frame.thread->lock);
			return Claim(a_frame.thread->latest, a_frame.order);
		}

		/** @brief Claim for layer a_index. */
		bool ClaimLayer(int a_index, const std::vector<Piece>& a_pieces)
		{
			auto& published = PublishedUiLayers();
			std::lock_guard guard(published.lock);
			return !a_pieces.empty() && Claim(published.layers[a_index], a_pieces.back().order);
		}

		bool AnyList(const std::array<std::vector<Piece>, kMaxUiLayers>& a_layers)
		{
			return std::ranges::any_of(a_layers, [](const std::vector<Piece>& a_layer) { return !a_layer.empty(); });
		}

		/** @brief Guest mode: layer a_index's texture at the swap chain's size, made or remade under the guest layers' lock. */
		bool EnsureGuestLayer(GuestLayer& a_layer, int a_index, UINT a_width, UINT a_height)
		{
			if (a_layer.texture && a_layer.width == a_width && a_layer.height == a_height)
				return true;
			a_layer = {};
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_width;
			desc.Height = a_height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;  // the overlay's, which is copied into it
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(Device()->CreateTexture2D(&desc, nullptr, a_layer.texture.put())) ||
				FAILED(Device()->CreateShaderResourceView(a_layer.texture.get(), nullptr, a_layer.srv.put()))) {
				logger::warn("[ORG] foreign draws: UI layer {} ({}x{}) could not be made", a_index, a_width, a_height);
				a_layer = {};
				return false;
			}
			const auto name = fmt::format("ForeignDraws::UiLayer{}", a_index);
			Util::SetResourceName(a_layer.texture.get(), name.c_str());
			Util::SetResourceName(a_layer.srv.get(), (name + " SRV").c_str());
			a_layer.width = a_width;
			a_layer.height = a_height;
			return true;
		}
	}

	void Composite(IDXGISwapChain* a_swapChain)
	{
		if (!a_swapChain || !Enabled())
			return;
		EndThreadFrame();
		auto& state = GetState();
		const auto taken = TakeLists();
		const auto& layers = taken.layers;
		for (const auto& owed : taken.owed)
			Immediate()->ExecuteCommandList(owed.list.get(), TRUE);
		{
			// A layer no plugin draws any more gives its texture back; the displays that read it hold their own reference.
			std::lock_guard guard(state.guestLayersLock);
			for (int i = 0; i < kMaxUiLayers; ++i)
				if (layers[i].empty())
					state.guestLayers[i] = {};
		}
		if (taken.frames.empty() && !AnyList(layers))
			return;
		winrt::com_ptr<ID3D11Texture2D> backBuffer;
		if (FAILED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()))) || !backBuffer)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		backBuffer->GetDesc(&desc);
		auto& composer = state.composer;
		if (!EnsureComposer(composer))
			return;
		winrt::com_ptr<ID3D11RenderTargetView> overlayRtv;
		winrt::com_ptr<ID3D11ShaderResourceView> overlaySrv;
		winrt::com_ptr<ID3D11Texture2D> overlayTexture;
		{
			std::lock_guard guard(state.overlay.lock);
			// Lists recorded before a resize drew on the old target; the composite reads the current one, so the frame after a resize
			// shows no overlay.
			if (!EnsureOverlay(state.overlay, desc.Width, desc.Height))
				return;
			overlayRtv = state.overlay.rtv;
			overlaySrv = state.overlay.srv;
			overlayTexture = state.overlay.texture;
		}
		auto* immediate = Immediate();
		ScopedPerfEvent event("CS foreign draws");
		static constexpr FLOAT kClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		// Each UI layer runs alone into the overlay, which is then copied into the layer's texture. The next frames' displays draw
		// it under their movies (UiLayerView).
		if (AnyList(layers)) {
			std::lock_guard guard(state.guestLayersLock);
			for (int i = 0; i < kMaxUiLayers; ++i) {
				auto& layer = state.guestLayers[i];
				if (layers[i].empty() || !EnsureGuestLayer(layer, i, desc.Width, desc.Height))
					continue;
				immediate->ClearRenderTargetView(overlayRtv.get(), kClear);
				for (const auto& piece : layers[i])
					immediate->ExecuteCommandList(piece.list.get(), TRUE);
				ClaimLayer(i, layers[i]);
				immediate->CopyResource(layer.texture.get(), overlayTexture.get());
				layer.written = true;
			}
		}
		if (taken.frames.empty())
			return;
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		// The swap chain is 10-bit in SDR too: HDR Display's frame state says whether it holds PQ.
		const bool hdr = globals::features::hdrDisplay.IsHDREnabledForFrame();
		std::uint32_t mode = 0;
		switch (desc.Format) {
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			rtvDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
			mode = hdr ? 1 : 0;
			break;
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			rtvDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			mode = 2;
			break;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			break;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			rtvDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			break;
		default:
			rtvDesc.Format = desc.Format;
			break;
		}
		// The back buffer's view lives for this present only, so no reference outlives a ResizeBuffers.
		winrt::com_ptr<ID3D11RenderTargetView> backRtv;
		if (FAILED(Device()->CreateRenderTargetView(backBuffer.get(), &rtvDesc, backRtv.put())))
			return;
		const auto& hdrSettings = globals::features::hdrDisplay.settings;
		const struct
		{
			std::uint32_t mode;
			float nits;
			float padding[2];
		} constants{ mode, static_cast<float>(hdrSettings.hdrPaperWhite) * hdrSettings.hdrUIBrightness, { 0.0f, 0.0f } };

		immediate->ClearRenderTargetView(overlayRtv.get(), kClear);
		// Each list starts and ends with the default state; TRUE keeps CS's own state on DXVK's context around it.
		for (const auto& frame : taken.frames) {
			for (const auto& piece : frame.pieces)
				immediate->ExecuteCommandList(piece.list.get(), TRUE);
			ClaimFrame(frame);
		}

		auto* context = composer.context.get();
		context->UpdateSubresource(composer.constants.get(), 0, nullptr, &constants, 0, 0);
		ID3D11RenderTargetView* targets[] = { backRtv.get() };
		context->OMSetRenderTargets(1, targets, nullptr);
		const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0.0f, 1.0f };
		context->RSSetViewports(1, &viewport);
		context->RSSetState(composer.raster.get());
		context->OMSetBlendState(composer.blend.get(), nullptr, 0xffffffffu);
		context->OMSetDepthStencilState(composer.depth.get(), 0);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		context->VSSetShader(composer.vs.get(), nullptr, 0);
		context->PSSetShader(composer.ps.get(), nullptr, 0);
		ID3D11ShaderResourceView* views[] = { overlaySrv.get() };
		context->PSSetShaderResources(0, 1, views);
		ID3D11Buffer* buffers[] = { composer.constants.get() };
		context->PSSetConstantBuffers(0, 1, buffers);
		context->Draw(3, 0);
		winrt::com_ptr<ID3D11CommandList> composite;
		if (SUCCEEDED(context->FinishCommandList(FALSE, composite.put())))
			immediate->ExecuteCommandList(composite.get(), TRUE);

	}

	namespace
	{
		/** @brief One texture of native mode's overlay ring: the side device writes it, CS's ImGui pass reads it. */
		struct NativeSlot
		{
			std::shared_ptr<SideDevice::RingTexture> backing;  // its descriptor keeps it alive until the GPU is done with it
			winrt::com_ptr<ID3D11RenderTargetView> rtv;
			org::OwnedDescriptorBinding binding;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;  // a UI layer's: the view the Scaleform displays hold (UiLayerView)
			std::uint64_t shownFrame = 0;                  // the last frame whose ImGui pass or displays read it
			UINT width = 0, height = 0;
		};

		/**
		 * @brief A ring of native textures one set of lists is shown through. The lists run into the shared overlay target, which is
		 * then copied into a ring texture; the newest finished texture is the one shown. The top overlay's ring is drawn by CS's ImGui
		 * frame, each UI layer's by the displays it is under. Render thread only, under lock (Resolve may run elsewhere).
		 */
		struct NativeRing
		{
			std::mutex lock;
			std::array<NativeSlot, 3> slots;
			int newest = -1;   // the texture shown, or none
			int pending = -1;  // the texture the side device is writing
			// Signalled after the side device's work on the pending texture. A fence, not an event query: D3D11On12 points a query
			// ended before a later ExecuteCommandList at whatever batch is being recorded when it is asked, so while lists keep running
			// (each ring's compose, plugins' updates and compute) a DONOTFLUSH query never reads done.
			winrt::com_ptr<ID3D11Fence> fence;
			std::uint64_t fenceValue = 0;
			std::uint64_t pendingSince = 0;  // the frame the pending texture's work was sent in
			bool warnedStuck = false;
			std::vector<std::uint64_t> composed;  // the overlay pieces newest or pending shows, by their orders
			bool failed = false;                                      // a ring texture or its fence could not be made: nothing is shown from then on
			int layer = -1;                            // the UI layer it shows, or -1 for the top overlay
		};

		/** @brief Frames a ring texture may stay pending before PrepareRing warns that the side device never finishes it. */
		constexpr std::uint64_t kStuckFrames = 300;

		NativeRing& Ring()
		{
			static NativeRing s_ring;
			return s_ring;
		}

		/** @brief The UI layers' rings. Their textures exist only while a plugin draws under a movie. */
		std::array<NativeRing, kMaxUiLayers>& LayerRings()
		{
			static std::array<NativeRing, kMaxUiLayers> s_rings;
			static const bool s_numbered = [] {
				for (int i = 0; i < kMaxUiLayers; ++i)
					s_rings[i].layer = i;
				return true;
			}();
			(void)s_numbered;
			return s_rings;
		}

		/** @brief The ImTextureID CS's ImGui frame draws a ring texture with. Resolve turns it back into the slot's descriptor. */
		std::uint64_t SlotId(const NativeSlot& a_slot)
		{
			return reinterpret_cast<std::uintptr_t>(a_slot.backing ? a_slot.backing->texture.get() : nullptr);
		}

		/**
		 * @brief Makes a ring texture at a size, imported into native with a bindless view. A UI layer's ring also gets a side-device
		 * view, which the displays hold. Render thread.
		 */
		bool EnsureSlot(const NativeRing& a_ring, NativeSlot& a_slot, int a_index, UINT a_width, UINT a_height)
		{
			if (a_slot.backing && a_slot.width == a_width && a_slot.height == a_height)
				return true;
			// The old texture's descriptor keeps it alive until the frames that read it retire.
			a_slot = {};
			auto* side = Side();
			const auto name = a_ring.layer < 0 ? fmt::format("ForeignDraws::NativeOverlay{}", a_index) : fmt::format("ForeignDraws::UiLayer{}.{}", a_ring.layer, a_index);
			auto backing = side->MakeRingTexture(name.c_str(), a_width, a_height);
			if (!backing || FAILED(side->device->CreateRenderTargetView(backing->texture.get(), nullptr, a_slot.rtv.put())) ||
				(a_ring.layer >= 0 && FAILED(side->device->CreateShaderResourceView(backing->texture.get(), nullptr, a_slot.srv.put())))) {
				logger::warn("[ORG] foreign draws: native texture {} ({}x{}) could not be made", name, a_width, a_height);
				a_slot = {};
				return false;
			}
			Util::SetResourceName(a_slot.rtv.get(), (name + " RTV").c_str());
			if (a_slot.srv)
				Util::SetResourceName(a_slot.srv.get(), (name + " SRV").c_str());
			rhi::SrvDesc srv{};
			srv.dimension = rhi::SrvDim::Texture2D;
			srv.formatOverride = rhi::helpers::ToRHI(DXGI_FORMAT_R8G8B8A8_UNORM);
			srv.tex2D.mostDetailedMip = 0;
			srv.tex2D.mipLevels = 1;
			const rhi::Resource image = backing->image.Get();
			a_slot.binding = ShaderBindings::CreateShaderResourceView(image, backing, srv);
			a_slot.backing = std::move(backing);
			a_slot.width = a_width;
			a_slot.height = a_height;
			return true;
		}
	}

	ID3D11Device* NativeDevice(const void* a_caller)
	{
		return NativeSide() && IsForeign(a_caller) ? SideDeviceOrNull() : nullptr;
	}

	ID3D11DeviceContext* NativeImmediate(const void* a_caller)
	{
		return NativeSide() && IsForeign(a_caller) ? SideImmediateOrNull() : nullptr;
	}

	HRESULT NativeBackBuffer(const void* a_caller, REFIID a_riid, void** a_out)
	{
		if (!NativeDevice(a_caller))
			return E_NOINTERFACE;
		D3D11_VIEWPORT viewport{};
		if (!OverlayTarget(viewport))
			return E_FAIL;
		winrt::com_ptr<ID3D11Texture2D> texture;
		{
			auto& overlay = GetState().overlay;
			std::lock_guard guard(overlay.lock);
			texture = overlay.texture;
		}
		static std::once_flag s_logged;
		std::call_once(s_logged, [&] {
			logger::info("[ORG] foreign draws: {} asked for the back buffer and gets the overlay target", DescribeCaller(a_caller));
		});
		return texture ? texture->QueryInterface(a_riid, a_out) : E_FAIL;
	}

	void AdoptSideObject(ID3D11DeviceChild* a_object)
	{
		if (NativeSide())
			SideObjects::Adopt(SideDeviceOrNull(), a_object);
	}

	namespace
	{
		/** @brief ID3D10Multithread on the engine's context or device handle, for plugins (QueryMultithread). */
		class PluginMultithread final : public ID3D10Multithread
		{
		public:
			PluginMultithread(IUnknown* a_handle, winrt::com_ptr<ID3D10Multithread> a_side) :
				side(std::move(a_side))
			{
				handle.copy_from(a_handle);
			}

			// It is one more interface of the handle, so the handle answers for every other one.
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
		if (!NativeSide() || !a_target || !IsForeign(a_target))
			return {};
		static std::once_flag s_logged;
		std::call_once(s_logged, [&] {
			logger::info("[ORG] foreign draws: {} hooks menus' PostDisplay or Present, which native runs on two threads; its calls take turns",
				DescribeCaller(a_target));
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
		if (!a_view || !NativeSide())
			return Plain(a_view);
		EngineMirrors::MirrorPtr used;
		ID3D11ShaderResourceView* view = a_view;
		if (IsHandle(a_view)) {
			auto* side = Side();
			view = side ? EngineMirrors::ShaderResource(*side, a_view, used) : nullptr;
		} else
			used = EngineMirrors::UsedBy(a_view);
		UseMirror(t_record.get(), used);
		return view;
	}

	HRESULT CreateSideShaderResourceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc, ID3D11ShaderResourceView** a_out)
	{
		auto* side = Side();
		return side ? EngineMirrors::CreateShaderResourceView(*side, a_resource, a_desc, a_out) : E_FAIL;
	}

	HRESULT CreateSideDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc, ID3D11DepthStencilView** a_out)
	{
		auto* side = Side();
		return side ? EngineMirrors::CreateDepthStencilView(*side, a_resource, a_desc, a_out) : E_FAIL;
	}

	namespace
	{
		/** @brief Whether a_texture is one of the side device's that CS can read. a_desc gets its description. */
		bool IsReadableSideTexture(ID3D11Texture2D* a_texture, D3D11_TEXTURE2D_DESC& a_desc)
		{
			if (!a_texture || !NativeSide() || IsHandle(a_texture))
				return false;
			auto* side = Side();
			if (!side)
				return false;
			winrt::com_ptr<ID3D11Device> owner;
			a_texture->GetDevice(owner.put());
			if (owner.get() != side->device.get())
				return false;
			a_texture->GetDesc(&a_desc);
			return Readable(a_desc);
		}
	}

	bool ReadSideTexture(ID3D11Texture2D* a_texture, SideTextureContents& a_out)
	{
		D3D11_TEXTURE2D_DESC desc{};
		if (!IsReadableSideTexture(a_texture, desc))
			return false;
		auto* side = Side();
		const auto staging = MakeStaging(*side, desc);
		if (!staging)
			return false;
		// The immediate context is multithread protected, and the waiting Map follows the copy.
		side->immediate->CopyResource(staging.get(), a_texture);
		bool stillDrawing = false;
		return ReadStaging(side->immediate.get(), staging.get(), desc, true, a_out, stillDrawing);
	}

	std::uint64_t WatchSideTexture(ID3D11Texture2D* a_texture, SideContentsCallback a_onContents)
	{
		SideWatch watch;
		if (!a_onContents || !IsReadableSideTexture(a_texture, watch.desc))
			return 0;
		watch.texture.copy_from(a_texture);
		watch.onContents = std::move(a_onContents);
		auto& watches = Watches();
		std::scoped_lock lock(watches.lock);
		watch.token = watches.next++;
		const auto token = watch.token;
		watches.watches.push_back(std::move(watch));
		watches.count.store(static_cast<std::uint32_t>(watches.watches.size()), std::memory_order_release);
		return token;
	}

	void UnwatchSideTexture(std::uint64_t a_token)
	{
		if (!a_token)
			return;
		auto& watches = Watches();
		std::scoped_lock lock(watches.lock);
		std::erase_if(watches.watches, [&](const SideWatch& a_watch) { return a_watch.token == a_token; });
		watches.count.store(static_cast<std::uint32_t>(watches.watches.size()), std::memory_order_release);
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
		if (!a_view || Watches().count.load(std::memory_order_acquire) == 0)
			return;
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		NoteListWriteOf(resource.get());
	}

	namespace
	{
		/** @brief One present's runs of plugins' pieces on the side device's immediate context. */
		class PieceRunner
		{
		public:
			explicit PieceRunner(SideDevice::Backend& a_side) :
				side(a_side) {}

			/** @brief Runs a_pieces in order. The engine textures they read hold this frame's contents. A piece without a list ran already. */
			void operator()(std::span<const Piece> a_pieces)
			{
				std::vector<EngineMirrors::MirrorPtr> mirrors, stale;
				for (const auto& piece : a_pieces) {
					if (!piece.list)
						continue;
					ran = true;
					for (const auto& mirror : piece.mirrors) {
						EngineMirrors::AddUnique(mirrors, mirror);
						if (std::ranges::find(refreshed, mirror) == refreshed.end())
							EngineMirrors::AddUnique(stale, mirror);
					}
				}
				if (!stale.empty()) {
					EngineMirrors::Refresh(stale);
					std::ranges::move(stale, std::back_inserter(refreshed));
				}
				EngineMirrors::BeginUse(side, mirrors);
				for (const auto& piece : a_pieces)
					if (piece.list)
						side.immediate->ExecuteCommandList(piece.list.get(), FALSE);
				EngineMirrors::EndUse(side, mirrors);
				for (const auto& piece : a_pieces) {
					if (!piece.list)
						continue;
					// The next present copies what the lists wrote into watched textures.
					for (auto* written : piece.writes)
						NoteSideWrite(written);
					Readbacks::Done(piece.readbacks);
				}
			}

			/** @brief After the last run: collects the staging resources plugins read, and sends the work on. */
			void Finish()
			{
				ran |= Readbacks::Collect(side);
				if (ran)
					side.immediate->Flush();
			}

		private:
			SideDevice::Backend& side;
			std::vector<EngineMirrors::MirrorPtr> refreshed;
			bool ran = false;
		};

		/** @brief a_pieces without those that ran, and without those that run at the next present instead (a_claimed false: Claim). */
		std::vector<Piece> Unrun(std::vector<Piece> a_pieces, bool a_claimed)
		{
			std::erase_if(a_pieces, [&](const Piece& a_piece) { return a_piece.ran || (!a_claimed && (a_piece.once || a_piece.keep)); });
			return a_pieces;
		}

		/**
		 * @brief The start of a present, native mode: the pieces that run whatever is shown. Those are the owed ones, then the frames that
		 * draw nothing new on the overlay. What owed pieces draw on the overlay is cleared before the next compose.
		 */
		PresentLists RunUnshown(PieceRunner& a_run)
		{
			EndThreadFrame();
			RefreshSideWatches();
			auto taken = TakeLists();
			a_run(taken.owed);
			for (auto& frame : taken.frames) {
				if (!Waiting(frame.pieces) || std::ranges::any_of(frame.pieces, [](const Piece& a_piece) { return a_piece.overlay && !a_piece.ran; }))
					continue;
				a_run(Unrun(frame.pieces, ClaimFrame(frame)));
				std::erase_if(frame.pieces, [](const Piece& a_piece) { return !a_piece.overlay; });
			}
			return taken;
		}

		/**
		 * @brief Under a_ring's lock: a finished texture becomes the one shown, then the slot to compose a_pieces into (the orders of
		 * the overlay's pieces). -1 when they are shown already, there is nothing to show, a texture is still being written (one at a
		 * time: a later present composes the newer lists) or every other slot is still read. A UI layer's ring with nothing to show
		 * gives its textures back once the GPU finished the frames that read them.
		 */
		int PrepareRing(NativeRing& a_ring, const std::vector<std::uint64_t>& a_pieces)
		{
			if (a_ring.failed)
				return -1;
			if (a_ring.pending >= 0) {
				// Native frames finish in a few frames; a texture the side device never finishes freezes what the ring shows.
				if (const std::uint64_t frame = ::RenderGraph::FrameClock::BeginFrame(); !a_ring.warnedStuck && frame > a_ring.pendingSince + kStuckFrames) {
					a_ring.warnedStuck = true;
					logger::warn("[ORG] foreign draws: the side device has not finished {} after {} frames; other plugins' draws shown there stop changing",
						a_ring.layer < 0 ? std::string("the overlay texture") : fmt::format("UI layer {}'s texture", a_ring.layer), kStuckFrames);
				}
				if (a_ring.fence->GetCompletedValue() >= a_ring.fenceValue) {
					const int finished = std::exchange(a_ring.pending, -1);
					// The pieces went away while it was written: nothing is shown.
					if (!a_ring.composed.empty())
						a_ring.newest = finished;
				}
			}
			const std::uint64_t completed = ::RenderGraph::FrameClock::GpuCompleted();
			if (a_pieces.empty()) {
				// Nothing to show; a texture still being written is dropped when it finishes.
				a_ring.newest = -1;
				a_ring.composed.clear();
				if (a_ring.layer >= 0 && a_ring.pending < 0)
					for (auto& slot : a_ring.slots)
						if (slot.backing && completed >= slot.shownFrame)
							slot = {};
				return -1;
			}
			if (a_pieces == a_ring.composed || a_ring.pending >= 0)
				return -1;
			for (int i = 0; i < static_cast<int>(a_ring.slots.size()); ++i)
				if (i != a_ring.newest && completed >= a_ring.slots[i].shownFrame)
					return i;
			return -1;
		}

		/**
		 * @brief Under a_ring's lock: runs a_pieces with a_run into the cleared overlay target and copies it into slot a_target, which
		 * becomes the one being written and shows a_shown. The top overlay's ring gets straight alpha, for ImGui's own blend; a UI
		 * layer's keeps the overlay's premultiplied colour, which the displays blend with ONE / INV_SRC_ALPHA. False when the ring
		 * failed and the pieces did not run.
		 */
		bool ComposeRing(NativeRing& a_ring, int a_target, PieceRunner& a_run, std::span<const Piece> a_pieces, std::vector<std::uint64_t>&& a_shown,
			ID3D11RenderTargetView* a_overlayRtv, ID3D11ShaderResourceView* a_overlaySrv, UINT a_width, UINT a_height)
		{
			auto* side = Side();
			auto* immediate = side->immediate.get();
			auto& composer = GetState().composer;
			winrt::com_ptr<ID3D11DeviceContext4> signaller;
			if (!a_ring.fence) {
				winrt::com_ptr<ID3D11Device5> device;
				if (FAILED(side->device->QueryInterface(IID_PPV_ARGS(device.put()))) ||
					FAILED(device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(a_ring.fence.put())))) {
					a_ring.fence = nullptr;
					logger::warn("[ORG] foreign draws: the side device cannot make a fence to tell when a native texture is written");
				}
			}
			if (!a_ring.fence || FAILED(immediate->QueryInterface(IID_PPV_ARGS(signaller.put()))) ||
				!EnsureSlot(a_ring, a_ring.slots[a_target], a_target, a_width, a_height)) {
				a_ring.failed = true;
				if (a_ring.layer < 0)
					logger::warn("[ORG] foreign draws: other plugins' overlays are not shown in native mode from now on");
				else
					logger::warn("[ORG] foreign draws: UI layer {} is not shown in native mode from now on", a_ring.layer);
				return false;
			}
			auto& slot = a_ring.slots[a_target];

			static constexpr FLOAT kClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			immediate->ClearRenderTargetView(a_overlayRtv, kClear);
			a_run(a_pieces);

			// Blending off: mode 3 divides the colour by alpha, mode 0 copies it as it is.
			const struct
			{
				std::uint32_t mode;
				float nits;
				float padding[2];
			} constants{ a_ring.layer < 0 ? 3u : 0u, 0.0f, { 0.0f, 0.0f } };
			auto* context = composer.context.get();
			context->UpdateSubresource(composer.constants.get(), 0, nullptr, &constants, 0, 0);
			side->BeginUse(*slot.backing);
			ID3D11RenderTargetView* targets[] = { slot.rtv.get() };
			context->OMSetRenderTargets(1, targets, nullptr);
			const D3D11_VIEWPORT slotViewport{ 0.0f, 0.0f, static_cast<float>(a_width), static_cast<float>(a_height), 0.0f, 1.0f };
			context->RSSetViewports(1, &slotViewport);
			context->RSSetState(composer.raster.get());
			context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
			context->OMSetDepthStencilState(composer.depth.get(), 0);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->VSSetShader(composer.vs.get(), nullptr, 0);
			context->PSSetShader(composer.ps.get(), nullptr, 0);
			ID3D11ShaderResourceView* views[] = { a_overlaySrv };
			context->PSSetShaderResources(0, 1, views);
			ID3D11Buffer* buffers[] = { composer.constants.get() };
			context->PSSetConstantBuffers(0, 1, buffers);
			context->Draw(3, 0);
			winrt::com_ptr<ID3D11CommandList> copy;
			if (SUCCEEDED(context->FinishCommandList(FALSE, copy.put())))
				immediate->ExecuteCommandList(copy.get(), FALSE);
			side->EndUse(*slot.backing);
			signaller->Signal(a_ring.fence.get(), ++a_ring.fenceValue);
			a_ring.pending = a_target;
			a_ring.pendingSince = ::RenderGraph::FrameClock::BeginFrame();
			a_ring.composed = std::move(a_shown);
			if (a_ring.layer < 0) {
				static std::once_flag s_firstCompose;
				std::call_once(s_firstCompose,
					[&] { logger::info("[ORG] foreign draws: the first native overlay texture ({}x{}), drawn by CS's ImGui frame", a_width, a_height); });
			} else {
				static std::once_flag s_firstLayer;
				std::call_once(s_firstLayer, [&] {
					logger::info("[ORG] foreign draws: the first native UI layer texture ({}x{}), drawn under the movies displayed after its draws", a_width, a_height);
				});
			}
			return true;
		}
	}

	void RunHeldPresent()
	{
		auto* const side = NativeSide() && Enabled() ? Side() : nullptr;
		if (!side)
			return;
		PieceRunner run(*side);
		RunUnshown(run);
		run.Finish();
	}

	void ComposeNative()
	{
		auto* const side = NativeSide() && Enabled() ? Side() : nullptr;
		if (!side)
			return;
		auto& state = GetState();
		PieceRunner run(*side);
		const auto taken = RunUnshown(run);

		// Each ring under its lock for the whole compose: the top overlay's, then the UI layers'.
		struct Job
		{
			NativeRing* ring;
			int target;
			std::vector<std::uint64_t> shown;
		};
		std::vector<Job> jobs;
		std::vector<std::unique_lock<std::mutex>> locks;
		// What a ring's texture is made from. Claimed here, once it is sure to run: until then the frame waits, or its thread replaces it.
		const auto pieces = [&](int a_layer, bool a_unrunOnly) {
			std::vector<Piece> out;
			const auto add = [&](const std::vector<Piece>& a_from, bool a_claimed) {
				for (const auto& piece : a_from)
					if (piece.list && (a_unrunOnly ? !piece.ran && (a_claimed || (!piece.once && !piece.keep)) : a_claimed || !piece.once))
						out.push_back(piece);
			};
			if (a_layer >= 0)
				add(taken.layers[a_layer], ClaimLayer(a_layer, taken.layers[a_layer]));
			else
				for (const auto& frame : taken.frames)
					add(frame.pieces, ClaimFrame(frame));
			return out;
		};
		const auto prepare = [&](NativeRing& a_ring) {
			locks.emplace_back(a_ring.lock);
			// A ring that shows nothing any more still owes the plugins their work.
			if (a_ring.failed) {
				run(pieces(a_ring.layer, true));
				return;
			}
			std::vector<std::uint64_t> shown;
			const auto show = [&](const std::vector<Piece>& a_pieces) {
				for (const auto& piece : a_pieces)
					if (piece.overlay)
						shown.push_back(piece.order);
			};
			if (a_ring.layer >= 0)
				show(taken.layers[a_ring.layer]);
			else
				for (const auto& frame : taken.frames)
					show(frame.pieces);
			if (const int target = PrepareRing(a_ring, shown); target >= 0)
				jobs.push_back({ &a_ring, target, std::move(shown) });
		};
		prepare(Ring());
		for (auto& ring : LayerRings())
			prepare(ring);

		if (!jobs.empty()) {
			D3D11_VIEWPORT viewport{};
			const auto overlayRtv = OverlayTarget(viewport);
			winrt::com_ptr<ID3D11ShaderResourceView> overlaySrv;
			{
				std::lock_guard overlayGuard(state.overlay.lock);
				overlaySrv = state.overlay.srv;
			}
			const UINT width = static_cast<UINT>(viewport.Width), height = static_cast<UINT>(viewport.Height);
			const bool shows = overlayRtv && overlaySrv && EnsureComposer(state.composer);
			ScopedPerfEvent event("CS foreign draws");
			for (auto& job : jobs) {
				if (!shows) {
					run(pieces(job.ring->layer, true));
					continue;
				}
				const auto input = pieces(job.ring->layer, false);
				if (!ComposeRing(*job.ring, job.target, run, input, std::move(job.shown), overlayRtv.get(), overlaySrv.get(), width, height))
					run(input);
			}
		}
		run.Finish();
	}

	void DescribeForPlugin(const void* a_caller, const ID3D11Texture2D* a_texture, D3D11_TEXTURE2D_DESC& a_desc)
	{
		// CS's own calls get the texture's real size, also inside a plugin's call: an OuterCaller doesn't count here.
		a_caller = Detail::ThroughPatches(a_caller);
		if (!NativeSide() || IsOwnCode(a_caller) || IsGameCode(a_caller) || !Enabled())
			return;
		if (const auto demand = Targets::DemandTargetOf(a_texture))
			a_desc = demand->desc;
	}

	bool HasNativeOverlay()
	{
		if (!NativeSide())
			return false;
		auto& ring = Ring();
		std::lock_guard guard(ring.lock);
		return ring.newest >= 0;
	}

	void DrawNativeOverlay()
	{
		if (!NativeSide())
			return;
		auto& ring = Ring();
		std::lock_guard guard(ring.lock);
		if (ring.newest < 0)
			return;
		// The D3D11 backend draws CS's first frames, before the graph's is installed, and cannot read the texture.
		if (!ImGuiBasicRHI::Installed())
			return;
		auto& slot = ring.slots[ring.newest];
		// The ImGui pass of the frame after the one beginning reads it at the latest (the overlay is drawn at its present).
		slot.shownFrame = ::RenderGraph::FrameClock::BeginFrame() + 1;
		ImGui::GetBackgroundDrawList()->AddImage(ImTextureRef(static_cast<ImTextureID>(SlotId(slot))), ImVec2(0.0f, 0.0f),
			ImVec2(static_cast<float>(slot.width), static_cast<float>(slot.height)));
	}

	bool ResolveNativeOverlay(std::uint64_t a_texture, std::uint32_t& a_index, std::shared_ptr<const void>& a_owner)
	{
		if (!a_texture || !NativeSide())
			return false;
		auto& ring = Ring();
		std::lock_guard guard(ring.lock);
		for (const auto& slot : ring.slots)
			if (slot.binding && SlotId(slot) == a_texture) {
				a_index = slot.binding.Index();
				a_owner = slot.binding.Owner();
				return true;
			}
		return false;
	}

	winrt::com_ptr<ID3D11ShaderResourceView> UiLayerView(int a_index)
	{
		if (a_index < 0 || a_index >= kMaxUiLayers || !Enabled())
			return nullptr;
		if (NativeSide()) {
			auto& ring = LayerRings()[a_index];
			std::lock_guard guard(ring.lock);
			if (ring.newest < 0)
				return nullptr;
			auto& slot = ring.slots[ring.newest];
			if (!slot.srv || !slot.binding)
				return nullptr;
			// The displays of the frame after the one beginning read it at the latest, as the ImGui pass does the top overlay's.
			slot.shownFrame = (std::max)(slot.shownFrame, ::RenderGraph::FrameClock::BeginFrame() + 1);
			return slot.srv;
		}
		auto& state = GetState();
		std::lock_guard guard(state.guestLayersLock);
		const auto& layer = state.guestLayers[a_index];
		return layer.written ? layer.srv : nullptr;
	}

	bool ResolveNativeUiLayer(const ID3D11ShaderResourceView* a_view, std::uint32_t& a_index, std::shared_ptr<const void>& a_owner)
	{
		if (!a_view || !NativeSide())
			return false;
		for (auto& ring : LayerRings()) {
			std::lock_guard guard(ring.lock);
			for (const auto& slot : ring.slots)
				if (slot.srv && slot.binding && slot.srv.get() == a_view) {
					a_index = slot.binding.Index();
					a_owner = slot.binding.Owner();
					return true;
				}
		}
		return false;
	}

	namespace
	{
		std::mutex g_shotLock;
		std::filesystem::path g_shotPath;

		/**
		 * @brief Native mode has no D3D11 back buffer to save, so a presented shot is the plugins' draws alone: the newest texture of
		 * each UI layer, in order, then the top overlay's over them, blended as the frame draws them and saved with straight alpha.
		 * Layers hold premultiplied colour, the top overlay straight alpha. With nothing shown it is a clear image at the overlay
		 * target's size and a_drawn is false. Render thread.
		 */
		HRESULT CaptureNativeOverlays(DirectX::ScratchImage& a_out, bool& a_drawn)
		{
			auto* side = Side();
			if (!side)
				return E_POINTER;
			std::vector<float> sum;  // premultiplied RGBA
			UINT width = 0, height = 0;
			const auto add = [&](NativeRing& a_ring) -> HRESULT {
				std::lock_guard guard(a_ring.lock);
				if (a_ring.newest < 0 || !a_ring.slots[a_ring.newest].backing)
					return S_OK;
				auto& texture = *a_ring.slots[a_ring.newest].backing;
				DirectX::ScratchImage captured;
				side->BeginUse(texture);
				const HRESULT result = DirectX::CaptureTexture(side->device.get(), side->immediate.get(), texture.texture.get(), captured);
				side->EndUse(texture);
				side->immediate->Flush();
				if (FAILED(result))
					return result;
				const DirectX::Image& source = *captured.GetImage(0, 0, 0);
				if (source.format != DXGI_FORMAT_R8G8B8A8_UNORM)
					return E_UNEXPECTED;
				if (sum.empty()) {
					width = static_cast<UINT>(source.width);
					height = static_cast<UINT>(source.height);
					sum.assign(std::size_t(width) * height * 4, 0.0f);
				} else if (source.width != width || source.height != height)
					return S_OK;  // a texture of a size the overlay target left: not part of this frame
				const bool premultiplied = a_ring.layer >= 0;
				for (UINT y = 0; y < height; ++y) {
					const std::uint8_t* row = source.pixels + std::size_t(y) * source.rowPitch;
					float* out = sum.data() + std::size_t(y) * width * 4;
					for (UINT x = 0; x < width; ++x, row += 4, out += 4) {
						const float alpha = row[3] / 255.0f;
						const float scale = premultiplied ? 1.0f / 255.0f : alpha / 255.0f;
						for (int c = 0; c < 3; ++c)
							out[c] = row[c] * scale + out[c] * (1.0f - alpha);
						out[3] = alpha + out[3] * (1.0f - alpha);
					}
				}
				return S_OK;
			};
			for (auto& layer : LayerRings())
				if (const HRESULT result = add(layer); FAILED(result))
					return result;
			if (const HRESULT result = add(Ring()); FAILED(result))
				return result;
			a_drawn = false;
			if (sum.empty()) {
				D3D11_VIEWPORT viewport{};
				if (!OverlayTarget(viewport))
					return E_FAIL;
				width = static_cast<UINT>(viewport.Width);
				height = static_cast<UINT>(viewport.Height);
				sum.assign(std::size_t(width) * height * 4, 0.0f);
			}
			if (const HRESULT result = a_out.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 1); FAILED(result))
				return result;
			const DirectX::Image& target = *a_out.GetImage(0, 0, 0);
			for (UINT y = 0; y < height; ++y) {
				std::uint8_t* row = target.pixels + std::size_t(y) * target.rowPitch;
				const float* in = sum.data() + std::size_t(y) * width * 4;
				for (UINT x = 0; x < width; ++x, row += 4, in += 4) {
					const float alpha = std::clamp(in[3], 0.0f, 1.0f);
					for (int c = 0; c < 3; ++c)
						row[c] = static_cast<std::uint8_t>(std::clamp(alpha > 0.0f ? in[c] / alpha : 0.0f, 0.0f, 1.0f) * 255.0f + 0.5f);
					row[3] = static_cast<std::uint8_t>(alpha * 255.0f + 0.5f);
					a_drawn |= row[3] != 0;
				}
			}
			return S_OK;
		}
	}

	void RequestPresentedShot(std::filesystem::path a_path)
	{
		std::lock_guard guard(g_shotLock);
		g_shotPath = std::move(a_path);
	}

	void ServePresentedShot(IDXGISwapChain* a_swapChain)
	{
		std::filesystem::path path;
		{
			std::lock_guard guard(g_shotLock);
			if (g_shotPath.empty())
				return;
			path = std::exchange(g_shotPath, {});
		}
		winrt::com_ptr<ID3D11Texture2D> backBuffer;
		DirectX::ScratchImage image;
		HRESULT result = E_POINTER;
		bool drawn = true;
		if (NativeSide()) {
			result = CaptureNativeOverlays(image, drawn);
		} else {
			result = a_swapChain ? a_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put())) : E_POINTER;
			if (SUCCEEDED(result))
				result = DirectX::CaptureTexture(globals::d3d::device, globals::d3d::context, backBuffer.get(), image);
		}
		if (SUCCEEDED(result))
			result = DirectX::SaveToWICFile(*image.GetImage(0, 0, 0), DirectX::WIC_FLAGS_FORCE_SRGB, DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), path.c_str());
		std::string outcome = drawn ? "saved" : "saved, without any plugin draw";
		if (FAILED(result))
			outcome = fmt::format("failed ({:#x})", static_cast<std::uint32_t>(result));
		logger::info("[TEST] presented shot {}: {}", path.string(), outcome);
	}

	void Install()
	{
		Snapshot::RegisterUpdateEnd([](const Snapshot::FrameSnapshot&) { EndThreadFrame(); });
	}
}
