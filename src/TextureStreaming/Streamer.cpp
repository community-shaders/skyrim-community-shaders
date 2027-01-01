#include "Streamer.h"
#include "Snapshot/Holders.h"

#include "Features/TextureStreaming.h"
#include "Globals.h"
#include "Policy.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Native/Native.h"
#include "TextureStreaming/GraphWindows.h"
#include "TextureStreaming/Report.h"
#include "Utils/Clocks.h"
#include "Utils/FileSystem.h"
#include "Utils/Logging.h"
#include "Utils/Switches.h"
#include "Vram/GraphMemory.h"
#include "Vram/Target.h"

#include <DirectXTex.h>
#include <ORGModuleServices/Async/PublishedValue.h>
#include <Resources/Mover.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace TextureStreaming
{
	namespace
	{
		// Of a DDS file: the magic, DDS_HEADER, and DDS_HEADER_DXT10 when its four-cc says so.
		constexpr std::uint32_t kDx10FourCC = 0x30315844;
		constexpr std::uint32_t kHeaderBytes = 0x80, kDx10HeaderBytes = 0x94;
		constexpr std::uint32_t kMaxDimension = 0x4000;
		constexpr std::chrono::milliseconds kTick{ 250 };
		// From this share of its budget on, the driver's use may be clamped to it.
		constexpr double kClampedShare = 0.995;
		constexpr std::uint64_t kWindowSlackShare = 8;  // see MeasureAllowance

		std::mutex g_settingsMutex;
		Settings g_settings;

		// The base window's largest side.
		std::uint32_t BaseSize()
		{
			static const std::uint32_t size = std::clamp(GetSettings().baseSize, 64u, 1024u);
			return size;
		}

		struct Texture
		{
			TextureId id = 0;
			std::string path;
			D3D11_TEXTURE2D_DESC desc{};
			std::uint32_t headerBytes = 0;
			std::uint32_t baseTop = 0;
			std::uint64_t fullBytes = 0;
			std::vector<std::uint64_t> bytesFrom;  // the window's bytes by its top

			// Keeps the view from being destroyed under a call that names it: the gone callback takes it first.
			std::mutex stateMutex;
			ID3D11ShaderResourceView* shell = nullptr;     // not held
			const ID3D11Resource* shellTexture = nullptr;  // an identity, which the shell keeps
			std::uint64_t residentBytes = 0;
			std::string failure;                                // of the last failed load
			std::shared_ptr<GraphWindows::Window> graphWindow;  // the shell's window

			std::atomic<std::uint32_t> residentTop{ Policy::kNoWindow };
			std::atomic<bool> baseReady{ false };  // a window exists, or a load failed
			Policy::FailedLoads failures;
			bool GaveUp() const { return failures.GaveUp(); }
			std::atomic<bool> baseRequested{ false };
			// One build at a time, from its request until its window is shown, has failed or was not needed. The first is RequestBase's to ask for.
			std::atomic<bool> building{ true };
			// The top of the window the build loads, from its start to its end.
			std::atomic<std::uint32_t> buildTop{ Policy::kNoWindow };
			std::atomic<const char*> pinnedBy{ "" };  // set before pinned
			std::atomic<bool> pinned{ false };        // set under stateMutex, so an install sees it or has ended before

			std::atomic<bool> texelRequested{ false };
			std::atomic<TexelState> texelState{ TexelState::Pending };
			std::array<float, 4> texel{};  // written before texelState leaves Pending

			// The tick's alone.
			Policy::Pace pace;
			float distanceFootprint = std::numeric_limits<float>::infinity();  // the finest noted this tick
			float visibleFootprint = std::numeric_limits<float>::infinity();
			std::atomic<std::uint32_t> wantedTop{ 0 };  // what a build takes when it starts
		};

		std::shared_mutex g_mutex;
		std::unordered_map<TextureId, std::shared_ptr<Texture>> g_textures;
		std::unordered_map<const void*, std::shared_ptr<Texture>> g_shells;
		std::atomic<TextureId> g_nextId{ 1 };

		std::shared_mutex g_hooksMutex;
		Scheduler g_scheduler;
		std::function<void(const ID3D11ShaderResourceView*)> g_windowListener;
		std::function<void(DemandSink&)> g_demandSource;
		std::function<void()> g_askDemand;

		std::mutex g_retiredMutex;
		std::vector<TextureId> g_retired;
		[[maybe_unused]] const bool g_streamerHolders = ::Snapshot::Holders::Register({ .name = "TextureStreaming.Textures", .bound = ::Snapshot::Holders::Bound::Record, .side = ::Snapshot::Holders::Side::Any, .count = [] {
																						   std::shared_lock lock(g_mutex);
																						   return ::Snapshot::Holders::Count{ .items = g_textures.size() + g_shells.size() };
																					   },
			.holds = "a streamed texture or its engine shell, let go by the shell's release callback" });
		[[maybe_unused]] const bool g_streamerRetiredHolders = ::Snapshot::Holders::Register({ .name = "TextureStreaming.Retired", .bound = ::Snapshot::Holders::Bound::Frame, .side = ::Snapshot::Holders::Side::Any, .count = [] {
																								  std::scoped_lock lock(g_retiredMutex);
																								  return ::Snapshot::Holders::Count{ .items = g_retired.size() };
																							  },
			.holds = "a released texture id waiting for the streaming worker's tick" });

		std::atomic<bool> g_ticking{ false };
		std::atomic<bool> g_noRoom{ false };  // the last build could not make its window

		std::mutex g_dumpMutex;
		struct Dump
		{
			std::filesystem::path path;
			std::function<void(std::size_t)> done;
			const char* report = nullptr;  // what the report is written for
		};
		std::vector<Dump> g_dumps;
		org::async::PublishedValue<const Stats> g_stats;  // the last tick's
		// Counted as it happens; GetStats adds these.
		std::atomic<std::uint64_t> g_residentBytes{ 0 }, g_fullBytes{ 0 }, g_withWindow{ 0 }, g_windowsBuilt{ 0 }, g_baseBuilds{ 0 }, g_loadFailures{ 0 }, g_passedThrough{ 0 },
			g_engineFailures{ 0 };

		std::shared_ptr<Texture> Find(TextureId a_id)
		{
			std::shared_lock lock(g_mutex);
			const auto it = g_textures.find(a_id);
			return it == g_textures.end() ? nullptr : it->second;
		}

		std::shared_ptr<Texture> FindShell(const void* a_view)
		{
			if (!Enabled() || !a_view)
				return nullptr;
			std::shared_lock lock(g_mutex);
			const auto it = g_shells.find(a_view);
			return it == g_shells.end() ? nullptr : it->second;
		}

		std::int64_t NowMs() { return Util::ClockNs() / 1'000'000; }

		std::uint32_t MipSide(std::uint32_t a_side, std::uint32_t a_mip) { return std::max(a_side >> a_mip, 1u); }

		std::uint64_t MipBytes(const D3D11_TEXTURE2D_DESC& a_desc, std::uint32_t a_mip, std::size_t* a_rowPitch = nullptr)
		{
			std::size_t row = 0, slice = 0;
			if (FAILED(DirectX::ComputePitch(a_desc.Format, MipSide(a_desc.Width, a_mip), MipSide(a_desc.Height, a_mip), row, slice)))
				return 0;
			if (a_rowPitch)
				*a_rowPitch = row;
			return slice;
		}

		std::uint64_t BytesFrom(const D3D11_TEXTURE2D_DESC& a_desc, std::uint32_t a_top)
		{
			std::uint64_t bytes = 0;
			for (std::uint32_t mip = a_top; mip < a_desc.MipLevels; ++mip)
				bytes += MipBytes(a_desc, mip);
			return bytes;
		}

		std::uint32_t LimitTop(const Texture& a_texture, std::uint32_t a_top)
		{
			std::uint32_t top = std::min(a_top, a_texture.baseTop);
			while (top > 0 && !Policy::TopAllowed(a_texture.desc.Width, a_texture.desc.Height, top))
				--top;
			return top;
		}

		// Loose files and plain archive entries seek. A compressed entry's stream reads through. Empty on success, else the step that failed and
		// the system's error. The engine keeps none of its own.
		std::string ReadFile(const std::string& a_path, std::uint64_t a_offset, std::uint64_t a_bytes, std::vector<std::byte>& a_out)
		{
			const auto failed = [&](const char* a_step) {
				const auto error = ::GetLastError();
				return std::format("could not {} the file for {} bytes at offset {} ({})", a_step, a_bytes, a_offset,
					error ? std::format("system error {}", error) : std::string("the system names no error: missing, or shorter than its header says"));
			};
			a_out.resize(a_bytes);
			::SetLastError(ERROR_SUCCESS);
			RE::BSResourceNiBinaryStream stream(a_path.c_str());
			if (!stream.good())
				return failed("open");
			// A step that worked may leave an error behind.
			::SetLastError(ERROR_SUCCESS);
			if (a_offset) {
				stream.seek(static_cast<std::int32_t>(a_offset));
				if (stream.tell() != a_offset)
					return failed("seek in");
				::SetLastError(ERROR_SUCCESS);
			}
			if (!stream.read(reinterpret_cast<char*>(a_out.data()), static_cast<std::uint32_t>(a_bytes)))
				return failed("read");
			return {};
		}

		// Of mips [a_top, last], which lie in a_bytes one after the other.
		std::vector<D3D11_SUBRESOURCE_DATA> Subresources(const D3D11_TEXTURE2D_DESC& a_desc, std::uint32_t a_top, const std::vector<std::byte>& a_bytes)
		{
			std::vector<D3D11_SUBRESOURCE_DATA> data;
			std::uint64_t offset = 0;
			for (std::uint32_t mip = a_top; mip < a_desc.MipLevels; ++mip) {
				std::size_t row = 0;
				const auto slice = MipBytes(a_desc, mip, &row);
				data.push_back({ a_bytes.data() + offset, static_cast<UINT>(row), static_cast<UINT>(slice) });
				offset += slice;
			}
			return data;
		}

		std::uint64_t WindowOffset(const Texture& a_texture, std::uint32_t a_top)
		{
			std::uint64_t offset = a_texture.headerBytes;
			for (std::uint32_t mip = 0; mip < a_top; ++mip)
				offset += MipBytes(a_texture.desc, mip);
			return offset;
		}

		// Decodes the block that holds the first texel of mip 0's last row. Empty on success, else why not.
		std::string ReadFileTexel(const Texture& a_texture, std::array<float, 4>& a_out)
		{
			const auto& desc = a_texture.desc;
			std::size_t row = 0, blockRow = 0, blockSlice = 0;
			MipBytes(desc, 0, &row);
			if (FAILED(DirectX::ComputePitch(desc.Format, 4, 4, blockRow, blockSlice)))
				return "its format has no block size";
			const std::uint32_t lastRow = desc.Height - 1;
			std::vector<std::byte> block;
			if (auto why = ReadFile(a_texture.path, a_texture.headerBytes + std::uint64_t(lastRow / 4) * row, blockSlice, block); !why.empty())
				return why;
			const DirectX::Image compressed{ 4, 4, desc.Format, blockRow, blockSlice, reinterpret_cast<std::uint8_t*>(block.data()) };
			DirectX::ScratchImage decoded;
			if (FAILED(DirectX::Decompress(compressed, DXGI_FORMAT_R32G32B32A32_FLOAT, decoded)))
				return "its block could not be decoded";
			const auto* image = decoded.GetImage(0, 0, 0);
			if (!image)
				return "its block could not be decoded";
			std::memcpy(a_out.data(), image->pixels + (lastRow % 4) * image->rowPitch, sizeof(a_out));
			return {};
		}

		void ReadRequestedTexel(Texture& a_texture)
		{
			std::string why;
			// The scheduler would keep the exception to itself, and the texel would stay pending.
			try {
				why = ReadFileTexel(a_texture, a_texture.texel);
			} catch (const std::exception& e) {
				why = std::format("it threw: {}", e.what());
			}
			if (!why.empty())
				logger::warn("[TextureStreaming] {}: could not read its last row: {}", a_texture.path, why);
			a_texture.texelState.store(why.empty() ? TexelState::Ready : TexelState::NotStreamed, std::memory_order_release);
		}

		void Fail(Texture& a_texture, Policy::LoadFailure a_failure, std::string a_why)
		{
			g_loadFailures.fetch_add(1, std::memory_order_relaxed);
			const bool hadGivenUp = a_texture.GaveUp();
			const auto failures = a_texture.failures.Add(a_failure, NowMs());
			if (a_failure == Policy::LoadFailure::Window) {
				// Without room every load fails, for the same reason.
				if (!g_noRoom.exchange(true, std::memory_order_relaxed) && failures == 1)
					logger::warn("[TextureStreaming] {}: {}; it is tried again, and so are others, which are not logged until a window can be made", a_texture.path, a_why);
			} else if (a_texture.GaveUp()) {
				if (!hadGivenUp)
					logger::warn("[TextureStreaming] {}: {}; {} failures in a row; it is tried again now and then", a_texture.path, a_why, failures);
			} else if (failures == 1) {
				logger::warn("[TextureStreaming] {}: {}; it is tried again", a_texture.path, a_why);
			}
			{
				std::scoped_lock state(a_texture.stateMutex);
				a_texture.failure = std::move(a_why);
			}
			// Opens the gate: who asks now is told that the load failed. The tick asks for it again.
			a_texture.baseReady.store(true, std::memory_order_release);
		}

		/** @brief A window's mips, read from the file. */
		struct WindowRead
		{
			std::uint32_t resident = Policy::kNoWindow;  // when the build started
			std::uint32_t top = 0;
			std::uint64_t bytes = 0;
			D3D11_TEXTURE2D_DESC desc{};
			std::vector<std::byte> contents;
			std::vector<D3D11_SUBRESOURCE_DATA> data;
		};

		/** @brief False when the texture has the window it wants, or it can't be read. */
		bool ReadWindow(Texture& a_texture, WindowRead& a_read)
		{
			a_read.resident = a_texture.residentTop.load(std::memory_order_relaxed);
			const bool pinned = a_texture.pinned.load(std::memory_order_acquire);
			// What there is to see comes first, so a pinned texture starts with its base too.
			const bool first = a_read.resident == Policy::kNoWindow;
			const auto wanted = pinned ? 0u : a_texture.wantedTop.load(std::memory_order_relaxed);
			a_read.top = LimitTop(a_texture, first ? a_texture.baseTop : wanted);
			if (a_read.resident == a_read.top || !Policy::Shows(pinned, a_read.resident, a_read.top))
				return false;
			a_texture.buildTop.store(a_read.top, std::memory_order_release);
			a_read.bytes = BytesFrom(a_texture.desc, a_read.top);
			if (auto why = ReadFile(a_texture.path, WindowOffset(a_texture, a_read.top), a_read.bytes, a_read.contents); !why.empty()) {
				Fail(a_texture, Policy::LoadFailure::File, std::move(why));
				return false;
			}
			a_read.desc = a_texture.desc;
			a_read.desc.Width = MipSide(a_read.desc.Width, a_read.top);
			a_read.desc.Height = MipSide(a_read.desc.Height, a_read.top);
			a_read.desc.MipLevels = a_read.desc.MipLevels - a_read.top;
			a_read.data = Subresources(a_texture.desc, a_read.top, a_read.contents);
			return true;
		}

		void CountBuild(const WindowRead& a_read)
		{
			g_noRoom.store(false, std::memory_order_relaxed);
			if (a_read.resident == Policy::kNoWindow)
				g_baseBuilds.fetch_add(1, std::memory_order_relaxed);
		}

		void NotifyWindow(const ID3D11ShaderResourceView* a_shell)
		{
			std::function<void(const ID3D11ShaderResourceView*)> listener;
			{
				std::shared_lock lock(g_hooksMutex);
				listener = g_windowListener;
			}
			if (listener)
				listener(a_shell);
		}

		/** @brief The shell's binds read a_window from here on. */
		void Install(Texture& a_texture, std::uint32_t a_top, std::uint64_t a_bytes, const std::shared_ptr<GraphWindows::Window>& a_window)
		{
			const ID3D11ShaderResourceView* shell = nullptr;
			std::uint32_t resident = Policy::kNoWindow;
			bool hadFailed = false;
			std::shared_ptr<GraphWindows::Window> replaced;  // let go outside the lock
			{
				std::scoped_lock state(a_texture.stateMutex);
				if (!a_texture.shell || !Policy::Shows(a_texture.pinned.load(std::memory_order_relaxed), a_texture.residentTop.load(std::memory_order_relaxed), a_top))
					return;
				shell = a_texture.shell;
				RenderGraph::Engine::Native::StreamSetWindow(a_texture.shell, GraphWindows::ViewOf(*a_window));
				g_residentBytes.fetch_add(a_bytes, std::memory_order_relaxed);
				g_residentBytes.fetch_sub(a_texture.residentBytes, std::memory_order_relaxed);
				a_texture.residentBytes = a_bytes;
				replaced = std::exchange(a_texture.graphWindow, a_window);
				if (replaced)
					GraphWindows::NoteHidden(*replaced);
				resident = a_texture.residentTop.exchange(a_top, std::memory_order_acq_rel);
				hadFailed = a_texture.failures.End();
			}
			if (resident == Policy::kNoWindow)
				g_withWindow.fetch_add(1, std::memory_order_relaxed);
			g_windowsBuilt.fetch_add(1, std::memory_order_relaxed);
			a_texture.baseReady.store(true, std::memory_order_release);

			// Nobody holds a texture's first window yet, but after a failure somebody may hold the answer that there is none.
			if (resident != Policy::kNoWindow || hadFailed)
				NotifyWindow(shell);
		}

		/** @brief Shows a_to, the relocation mover's copy of a_from, if the shell still shows a_from. Render thread, in the relocation commit. */
		bool ReplaceGraphWindow(Texture& a_texture, const std::shared_ptr<GraphWindows::Window>& a_from, const std::shared_ptr<GraphWindows::Window>& a_to)
		{
			const ID3D11ShaderResourceView* shell = nullptr;
			std::shared_ptr<GraphWindows::Window> replaced;  // let go outside the lock
			{
				std::scoped_lock state(a_texture.stateMutex);
				if (!a_texture.shell || !a_to || a_texture.graphWindow != a_from)
					return false;
				shell = a_texture.shell;
				RenderGraph::Engine::Native::StreamSetWindow(a_texture.shell, GraphWindows::ViewOf(*a_to));
				replaced = std::exchange(a_texture.graphWindow, a_to);
				if (replaced)
					GraphWindows::NoteHidden(*replaced);
			}
			NotifyWindow(shell);
			return true;
		}

		/**
		 * @brief Builds every window but a texture's first, in order, on one of the streaming domain's threads. The other stays free for first
		 * windows, which objects wait for.
		 */
		::RenderGraph::Frame::JobLane<TextureId>& WindowLane()
		{
			static auto* lane = new ::RenderGraph::Frame::JobLane<TextureId>({ "texture windows", ::RenderGraph::Frame::Executor::Streaming },
				[](TextureId& a_id) { (void)BuildWindowAsync(a_id); });
			return *lane;
		}

		/** @brief Has the window built that the texture wants when the build starts, unless a build is under way. */
		void Ask(Texture& a_texture)
		{
			if (!a_texture.building.exchange(true, std::memory_order_acq_rel))
				(void)WindowLane().Post(a_texture.id);
		}

		void EndBuild(Texture& a_texture)
		{
			a_texture.buildTop.store(Policy::kNoWindow, std::memory_order_relaxed);
			// An exchange, so that a pin whose Ask came too early is seen here.
			(void)a_texture.building.exchange(false, std::memory_order_acq_rel);
			if (a_texture.pinned.load(std::memory_order_acquire) && a_texture.residentTop.load(std::memory_order_acquire) != 0 && !a_texture.failures.Count())
				Ask(a_texture);
		}

		/** @brief Makes the window here. It is installed once its mips are in (GraphWindows::Queue). */
		std::shared_ptr<PendingWindow> QueueWindow(const std::shared_ptr<Texture>& a_texture, const WindowRead& a_read)
		{
			GraphWindows::Upload upload;
			upload.desc = a_read.desc;
			upload.path = a_texture->path;
			upload.mips = a_read.data;
			upload.install = [texture = std::weak_ptr<Texture>(a_texture), top = a_read.top, bytes = a_read.bytes](const std::shared_ptr<GraphWindows::Window>& a_window) {
				if (const auto locked = texture.lock()) {
					Install(*locked, top, bytes, a_window);
					EndBuild(*locked);
				}
			};
			upload.shell.shows = [texture = std::weak_ptr<Texture>(a_texture)](const GraphWindows::Window& a_window) {
				const auto locked = texture.lock();
				if (!locked)
					return false;
				std::scoped_lock state(locked->stateMutex);
				return locked->shell && locked->graphWindow.get() == &a_window;
			};
			upload.shell.replace = [texture = std::weak_ptr<Texture>(a_texture)](const std::shared_ptr<GraphWindows::Window>& a_from, const std::shared_ptr<GraphWindows::Window>& a_to) {
				const auto locked = texture.lock();
				return locked && ReplaceGraphWindow(*locked, a_from, a_to);
			};
			std::string why;
			auto pending = GraphWindows::Queue(std::move(upload), why);
			if (pending)
				CountBuild(a_read);
			else
				Fail(*a_texture, Policy::LoadFailure::Window, std::move(why));
			return pending;
		}

		/**
		 * @brief What it throws (a full descriptor heap, no memory for the upload) is a failed load like any other, and the tick tries again. If that
		 * gives up a file nothing was loaded of, the listener hears it, since no window will come to tell who waits.
		 */
		std::shared_ptr<PendingWindow> Build(const std::shared_ptr<Texture>& a_texture)
		{
			auto& texture = *a_texture;
			std::shared_ptr<PendingWindow> pending;
			const bool hadGivenUp = texture.GaveUp();
			try {
				if (WindowRead read; ReadWindow(texture, read))
					pending = QueueWindow(a_texture, read);
			} catch (const std::exception& e) {
				Fail(texture, Policy::LoadFailure::Window, std::format("making its window failed: {}", e.what()));
			} catch (...) {
				Fail(texture, Policy::LoadFailure::Window, "making its window failed, with an exception that has no message");
			}
			if (pending)
				return pending;
			if (!hadGivenUp && texture.GaveUp() && texture.residentTop.load(std::memory_order_acquire) == Policy::kNoWindow) {
				const auto* shell = [&] {
					std::scoped_lock state(texture.stateMutex);
					return texture.shell;
				}();
				if (shell)
					NotifyWindow(shell);
			}
			EndBuild(texture);
			return nullptr;
		}

		/** @brief The texture's first window, once. Whoever waits for it is gated on this build (Scheduler). */
		void RequestFirst(Texture& a_texture)
		{
			if (a_texture.baseRequested.exchange(true, std::memory_order_acq_rel))
				return;
			std::shared_lock lock(g_hooksMutex);
			g_scheduler.post(a_texture.id);
		}

		// The view's destructor has begun, so nothing may name it from here on.
		void OnGone(std::uint64_t a_id)
		{
			std::shared_ptr<Texture> texture;
			std::shared_ptr<GraphWindows::Window> graphWindow;  // let go outside the lock
			{
				std::unique_lock lock(g_mutex);
				const auto it = g_textures.find(a_id);
				if (it == g_textures.end())
					return;
				texture = std::move(it->second);
				g_textures.erase(it);
				g_shells.erase(texture->shell);
			}
			g_fullBytes.fetch_sub(texture->fullBytes, std::memory_order_relaxed);
			{
				std::scoped_lock state(texture->stateMutex);
				texture->shell = nullptr;
				g_residentBytes.fetch_sub(texture->residentBytes, std::memory_order_relaxed);
				texture->residentBytes = 0;
				graphWindow = std::move(texture->graphWindow);
				if (graphWindow)
					GraphWindows::NoteHidden(*graphWindow);
			}
			if (texture->residentTop.load(std::memory_order_acquire) != Policy::kNoWindow)
				g_withWindow.fetch_sub(1, std::memory_order_relaxed);
			std::scoped_lock lock(g_retiredMutex);
			g_retired.push_back(a_id);
		}

		bool StartsWith(std::string_view a_path, std::string_view a_prefix)
		{
			return a_path.size() >= a_prefix.size() && std::equal(a_prefix.begin(), a_prefix.end(), a_path.begin(), [](char a_a, char a_b) {
				return std::tolower(static_cast<unsigned char>(a_a)) == std::tolower(static_cast<unsigned char>(a_b));
			});
		}

		// BSResourceNiBinaryStream looks under Data, but a stream's own name may carry the folder already.
		std::string OpenablePath(std::string a_name)
		{
			if (StartsWith(a_name, "data\\"))
				a_name.erase(0, 5);
			return a_name;
		}

		// Only native draws read these, so they stay the engine's.
		bool DeniedPath(std::string_view a_path)
		{
			return std::ranges::any_of(std::array{ "textures\\interface\\", "textures\\sky\\", "textures\\water\\", "textures\\effects\\", "textures\\cubemaps\\" },
				[&](std::string_view a_prefix) { return StartsWith(a_path, a_prefix); });
		}

		bool BlockCompressed(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC4_UNORM:
			case DXGI_FORMAT_BC4_SNORM:
			case DXGI_FORMAT_BC5_UNORM:
			case DXGI_FORMAT_BC5_SNORM:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
				return true;
			default:
				return false;
			}
		}

		// Null for a plain block-compressed 2D texture with mips, whose description it fills. Anything else stays the engine's.
		const char* WhyNotStreamable(std::span<const std::byte> a_file, D3D11_TEXTURE2D_DESC& a_desc, std::uint32_t& a_headerBytes)
		{
			DirectX::TexMetadata meta{};
			if (FAILED(DirectX::GetMetadataFromDDSMemory(a_file.data(), a_file.size(), DirectX::DDS_FLAGS_NONE, meta)))
				return "not a DDS file DirectXTex reads";
			if (meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.arraySize != 1 || meta.IsCubemap())
				return "a cube, array or 3D texture";
			if (!BlockCompressed(meta.format))
				return "not block-compressed";
			if (std::max(meta.width, meta.height) <= BaseSize())
				return "no larger than the smallest size";
			if (meta.mipLevels < 2)
				return "no mips";
			if (meta.width > kMaxDimension || meta.height > kMaxDimension)
				return "too large";
			if (!Policy::FileStreams(static_cast<std::uint32_t>(meta.width), static_cast<std::uint32_t>(meta.height), static_cast<std::uint32_t>(meta.mipLevels)))
				return "a side that is not a multiple of 4, or more mips than its size has";
			const auto* words = reinterpret_cast<const std::uint32_t*>(a_file.data());
			a_headerBytes = words[21] == kDx10FourCC ? kDx10HeaderBytes : kHeaderBytes;
			a_desc = { .Width = static_cast<UINT>(meta.width),
				.Height = static_cast<UINT>(meta.height),
				.MipLevels = static_cast<UINT>(meta.mipLevels),
				.ArraySize = 1,
				.Format = meta.format,
				.SampleDesc = { .Count = 1 },
				.BindFlags = D3D11_BIND_SHADER_RESOURCE };
			return nullptr;
		}

		// Makes the block the engine's loader allocates, with the shell in it. Null leaves the load to the engine, for a_left.
		RE::BSGraphics::Texture* MakeShell(RE::NiBinaryStream* a_stream, void* a_header, const std::string& a_name, const char*& a_left)
		{
			// Logged, since such a file should have streamed.
			const auto refuse = [&](const char* a_why, const std::string& a_path) -> RE::BSGraphics::Texture* {
				a_left = a_why;
				static Util::ReasonLog s_refused("[TextureStreaming] a texture is left to the engine's loader", spdlog::level::warn);
				s_refused.Report(std::format("{}: {}", a_path, a_why));
				return nullptr;
			};
			auto path = OpenablePath(a_name);
			if (path.empty() || DeniedPath(path)) {
				a_left = path.empty() ? "its stream has no file name" : "a folder that is never streamed";
				return nullptr;
			}
			std::array<std::byte, kDx10HeaderBytes> file{};
			RE::NiBinaryStream::BufferInfo info{};
			a_stream->get_info(info);
			if (info.totalSize < file.size()) {
				a_left = "smaller than a DDS header";
				return nullptr;
			}
			// Read from a stream of its own: the engine's load needs its stream untouched, and a rewind does not restore it.
			RE::BSResourceNiBinaryStream header(path.c_str());
			if (!header.good() || !header.read(reinterpret_cast<char*>(file.data()), static_cast<std::uint32_t>(file.size())))
				return refuse("its header could not be read", path);

			auto entry = std::make_shared<Texture>();
			if (const char* why = WhyNotStreamable(file, entry->desc, entry->headerBytes)) {
				a_left = why;
				return nullptr;
			}
			const auto bytes = BytesFrom(entry->desc, 0);
			if (!bytes || info.totalSize < entry->headerBytes + bytes)
				return refuse("its file is shorter than its header says", path);

			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			if (!RenderGraph::Engine::Native::CreateStreamShell(entry->desc, texture.put(), view.put()))
				return refuse("native could not make its shell", path);
			entry->id = g_nextId.fetch_add(1, std::memory_order_relaxed);
			if (FAILED(RenderGraph::Engine::Native::StreamEnableView(view.get(), OnGone, entry->id)))
				return refuse("the device would not stream its shell", path);
			entry->path = std::move(path);
			entry->shell = view.get();
			entry->shellTexture = texture.get();
			entry->baseTop = Policy::BaseTop(entry->desc.Width, entry->desc.Height, entry->desc.MipLevels, BaseSize());
			entry->fullBytes = bytes;
			entry->bytesFrom.resize(entry->desc.MipLevels);
			for (std::uint32_t top = 0; top < entry->desc.MipLevels; ++top)
				entry->bytesFrom[top] = BytesFrom(entry->desc, top);
			if (a_header)
				std::memcpy(a_header, file.data() + 4, 0x7C);
			g_fullBytes.fetch_add(bytes, std::memory_order_relaxed);
			{
				std::unique_lock lock(g_mutex);
				g_textures[entry->id] = entry;
				g_shells[entry->shell] = entry;
			}

			auto* block = static_cast<RE::BSGraphics::Texture*>(RE::malloc(sizeof(RE::BSGraphics::Texture)));
			std::memset(static_cast<void*>(block), 0, sizeof(RE::BSGraphics::Texture));
			block->texture = REX::W32::AsW32(texture.detach());
			block->resourceView = REX::W32::AsW32(view.detach());
			return block;
		}

		// The finest footprint each texture was noted with this tick.
		class Sink final : public DemandSink
		{
		public:
			void Note(const ID3D11ShaderResourceView* a_view, float a_footprintLog2, DemandKind a_kind) override
			{
				if (auto texture = FindShell(a_view)) {
					auto& footprint = a_kind == DemandKind::Visible ? texture->visibleFootprint : texture->distanceFootprint;
					footprint = std::min(footprint, a_footprintLog2);
				}
			}
		};

		struct Controller
		{
			Policy::Pullback pullback;
			Stats stats;                     // what each tick publishes
			std::uint64_t outsideBytes = 0;  // device-local memory that is not ORG's allocator's: the swap chain, the driver
			std::uint64_t otherBytes = 0;    // what is not windows, smoothed
			bool measured = false;
			std::uint64_t reportedBytes = 0;  // the highest use a report was written for
			bool reportedOver = false;
		};

		struct MemoryReading
		{
			std::uint64_t heapSize = 0;      // the card's own VRAM
			std::uint64_t driverUsage = 0;   // this process's, as the driver reports it
			std::uint64_t driverBudget = 0;  // what the driver offers this process
			std::uint64_t allocated = 0;     // device-local memory ORG's allocator took from the driver
			std::uint64_t used = 0;          // of which in use
			std::uint64_t overflow = 0;      // in system memory for want of video memory
			std::uint64_t slack = 0;         // free space in blocks that hold no windows
			std::uint64_t windowSlack = 0;   // and in those that do
			bool clamped = false;            // use past the driver's budget cannot be read
		};

		/** @brief False when the driver reports no budget. */
		bool ReadMemory(MemoryReading& a_reading)
		{
			const auto heaps = Vram::GraphMemory::ReadHeaps();
			if (!heaps.local.valid || !heaps.local.budget)
				return false;
			a_reading.heapSize = heaps.local.capacity;
			a_reading.driverUsage = heaps.local.usage;
			a_reading.driverBudget = heaps.local.budget;
			// The spill pool's blocks hold the graph windows.
			const auto blocks = org::relocation::Mover::Get().Figures();
			a_reading.slack = blocks.freeBytes - std::min(blocks.freeBytes, blocks.spillFreeBytes);
			a_reading.windowSlack = blocks.spillFreeBytes;
			a_reading.allocated = heaps.local.allocatorBlocks;
			a_reading.used = heaps.local.allocatorUsed;
			a_reading.overflow = Vram::GraphMemory::SpilledBytes();
			a_reading.clamped = heaps.local.usageAtBudget ||
			                    static_cast<double>(a_reading.driverUsage) >= static_cast<double>(a_reading.driverBudget) * kClampedShare;
			return true;
		}

		/**
		 * @brief What the windows may take: the shared target (Vram/Target.h) less what everything else uses.
		 *
		 * ORG's allocator counts itself, wherever its memory lies, because the driver's figures stop at its budget. While AMD's driver reports the use
		 * as the budget at most, what is not the allocator's cannot be read either, and would seem to rise with each block freed, so the last value
		 * stays.
		 *
		 * Free space in memory blocks is use too. In the windows' blocks it grows as windows are given up, until the mover has emptied a block, so
		 * counted in full each released window would take room from the rest. Only a share of the windows' size counts, about what stays free after.
		 */
		bool MeasureAllowance(Controller& a_controller, std::uint64_t& a_allowance)
		{
			MemoryReading reading;
			if (!ReadMemory(reading))
				return false;
			const auto [heapSize, driverUsage, driverBudget, allocated, used, overflow, slack, windowSlack, clamped] = reading;

			const std::uint64_t outside = driverUsage > allocated ? driverUsage - allocated : 0;
			if (!clamped || !a_controller.measured)
				a_controller.outsideBytes = outside;
			const std::uint64_t resident = g_residentBytes.load(std::memory_order_relaxed);
			const std::uint64_t total = used + a_controller.outsideBytes + overflow + slack;
			std::uint64_t other = (total > resident ? total - resident : 0) + std::min(windowSlack, resident / kWindowSlackShare);
			// What waits to be freed makes room without the windows' help.
			other -= std::min(other, Vram::Target().PendingFrees());
			// A rise counts within a second or so. A fall takes tens, so that a load's spike passes.
			if (!a_controller.measured)
				a_controller.otherBytes = other;
			else if (other > a_controller.otherBytes)
				a_controller.otherBytes += (other - a_controller.otherBytes) / 4;
			else
				a_controller.otherBytes -= (a_controller.otherBytes - other) / 20;
			a_controller.measured = true;

			const std::uint64_t cap = std::uint64_t(GetSettings().budgetMB) << 20;
			const std::uint64_t budget = Vram::Target().Budget(driverBudget);
			const std::uint64_t target = Vram::Target().Limit(driverBudget);
			a_allowance = Policy::Allowance({ budget, Vram::Target().Aim(driverBudget), Vram::Target().Highest(driverBudget), cap }, a_controller.otherBytes);

			auto& stats = a_controller.stats;
			stats.cardBytes = heapSize;
			stats.driverBudgetBytes = driverBudget;
			stats.budgetBytes = budget;
			stats.targetBytes = cap ? std::min(cap, target) : target;
			stats.usedBytes = total + windowSlack;
			stats.overflowBytes = overflow;
			stats.otherBytes = a_controller.otherBytes;
			stats.outsideBytes = a_controller.outsideBytes;
			stats.allowanceBytes = a_allowance;
			return true;
		}

		std::uint32_t TopFor(const Texture& a_texture, float a_footprint, float a_pullback)
		{
			if (!std::isfinite(a_footprint))
				return a_texture.baseTop;
			return Policy::TopForFootprint(std::max(a_texture.desc.Width, a_texture.desc.Height), a_footprint + a_pullback, a_texture.baseTop);
		}
		std::uint32_t VisibleTop(const Texture& a_texture, float a_pullback) { return TopFor(a_texture, a_texture.visibleFootprint, a_pullback); }
		std::uint32_t DistanceTop(const Texture& a_texture, float a_pullback) { return TopFor(a_texture, a_texture.distanceFootprint, a_pullback); }

		// A holder that does not follow swaps stays pinned at full.
		std::uint32_t WantedTop(const Texture& a_texture, float a_distance, float a_visible)
		{
			if (a_texture.pinned.load(std::memory_order_relaxed))
				return 0;
			return LimitTop(a_texture, std::min(VisibleTop(a_texture, a_visible), DistanceTop(a_texture, a_distance)));
		}

		void DrainRetired()
		{
			std::vector<TextureId> retired;
			{
				std::scoped_lock lock(g_retiredMutex);
				retired.swap(g_retired);
			}
			std::shared_lock lock(g_hooksMutex);
			if (g_scheduler.retire)
				for (const auto id : retired)
					g_scheduler.retire(id);
		}

		void WriteTextures(const std::filesystem::path& a_path, const std::vector<std::shared_ptr<Texture>>& a_textures)
		{
			std::ofstream out(a_path);
			out << "path\twidth\theight\tbaseTop\tresident\twanted\tbuilding\tvisible\tdistance\tpinned\tfailed\tresidentBytes\twantedBytes\tfullBytes\tfullSide\tresidentSide\twantedSide\n";
			for (const auto& texture : a_textures) {
				const auto& t = *texture;
				const auto resident = t.residentTop.load(std::memory_order_acquire);
				const bool has = resident != Policy::kNoWindow;
				const auto side = [&](std::uint32_t a_top) { return std::max(std::max(t.desc.Width, t.desc.Height) >> a_top, 1u); };
				out << t.path << '\t' << t.desc.Width << '\t' << t.desc.Height << '\t' << t.baseTop << '\t' << (has ? static_cast<int>(resident) : -1) << '\t' << t.wantedTop.load(std::memory_order_relaxed) << '\t'
				    << t.building.load(std::memory_order_relaxed) << '\t' << t.visibleFootprint << '\t' << t.distanceFootprint << '\t'
				    << t.pinned.load(std::memory_order_relaxed) << '\t' << t.failures.Count() << '\t' << (has ? t.bytesFrom[resident] : 0) << '\t'
				    << t.bytesFrom[t.wantedTop.load(std::memory_order_relaxed)] << '\t' << t.fullBytes << '\t' << side(0) << '\t' << (has ? side(resident) : 0u) << '\t' << side(t.wantedTop.load(std::memory_order_relaxed)) << '\n';
			}
			logger::info("[TextureStreaming] wrote {} textures to {}", a_textures.size(), Util::PathHelpers::ToUtf8(a_path));
		}

		// On the tick's thread, after it chose what each texture wants.
		const char* CauseOf(const Texture& a_texture)
		{
			const auto resident = a_texture.residentTop.load(std::memory_order_acquire);
			if (resident == Policy::kNoWindow)
				return a_texture.GaveUp() ? "nothing loaded, the file can't be read" : a_texture.baseRequested.load(std::memory_order_relaxed) ? "nothing loaded yet" :
				                                                                                                                                 "never asked for";
			if (a_texture.pinned.load(std::memory_order_relaxed))
				return "pinned to full size";
			if (resident >= a_texture.baseTop)
				return "at the smallest size";
			if (a_texture.wantedTop.load(std::memory_order_relaxed) > resident)
				return "larger than wanted";
			return std::isfinite(a_texture.visibleFootprint) ? "wanted on screen" : "wanted by distance";
		}

		void WriteReport(std::string_view a_why, const std::vector<std::shared_ptr<Texture>>& a_textures)
		{
			std::vector<Report::Streamed> streamed;
			streamed.reserve(a_textures.size());
			for (const auto& texture : a_textures) {
				const auto& t = *texture;
				const auto resident = t.residentTop.load(std::memory_order_acquire);
				const bool has = resident != Policy::kNoWindow;
				streamed.push_back({ t.path, CauseOf(t), t.pinnedBy.load(std::memory_order_relaxed), has ? t.bytesFrom[resident] : 0, has ? t.bytesFrom[t.wantedTop.load(std::memory_order_relaxed)] : 0, t.fullBytes });
			}
			Report::Write(a_why, GetStats(), streamed);
		}

		void WriteDumps(const std::vector<std::shared_ptr<Texture>>& a_textures)
		{
			decltype(g_dumps) dumps;
			{
				std::scoped_lock lock(g_dumpMutex);
				dumps.swap(g_dumps);
			}
			for (const auto& [path, done, report] : dumps) {
				WriteTextures(path, a_textures);
				if (report)
					WriteReport(report, a_textures);
				if (done)
					done(a_textures.size());
			}
		}

		// Written when use first passes the target and at each new high, so a slow leak shows as a row of reports.
		void ReportMemory(Controller& a_controller, const std::vector<std::shared_ptr<Texture>>& a_textures)
		{
			constexpr std::uint64_t kNewHigh = 1ull << 30;
			const auto used = a_controller.stats.usedBytes;
			const auto target = a_controller.stats.targetBytes;
			const bool over = target && used > target;
			const char* why = nullptr;
			if (over && !a_controller.reportedOver)
				why = "use passed the target";
			else if (used >= a_controller.reportedBytes + kNewHigh)
				why = "use reached a new high";
			// Use that hovers at the target is reported once.
			if (over || used < target - target / 20)
				a_controller.reportedOver = over;
			if (!why)
				return;
			a_controller.reportedBytes = std::max(a_controller.reportedBytes, used);
			WriteReport(why, a_textures);
		}

		void Tick(Controller& a_controller)
		{
			ZoneScopedN("CS.TextureStreaming.Tick");
			DrainRetired();

			std::vector<std::shared_ptr<Texture>> textures;
			{
				std::shared_lock lock(g_mutex);
				textures.reserve(g_textures.size());
				for (const auto& [id, texture] : g_textures)
					textures.push_back(texture);
			}
			auto& stats = a_controller.stats;
			stats.textures = textures.size();
			stats.pinned = stats.wantedBytes = stats.visibleBytes = stats.behind = 0;
			// The dumps' readers want this tick's figures.
			const auto finish = [&](bool a_measured) {
				g_stats.Publish(std::make_shared<const Stats>(stats));
				if (a_measured)
					ReportMemory(a_controller, textures);
				WriteDumps(textures);
			};
			if (textures.empty()) {
				// The report covers what is not streamed too.
				std::uint64_t allowance = 0;
				return finish(MeasureAllowance(a_controller, allowance));
			}

			for (auto& texture : textures) {
				texture->distanceFootprint = std::numeric_limits<float>::infinity();
				texture->visibleFootprint = std::numeric_limits<float>::infinity();
			}
			Sink sink;
			{
				std::function<void(DemandSink&)> source;
				{
					std::shared_lock lock(g_hooksMutex);
					source = g_demandSource;
				}
				if (source)
					source(sink);
			}
			std::uint64_t allowance = std::numeric_limits<std::uint64_t>::max();
			const bool bounded = MeasureAllowance(a_controller, allowance);
			auto& pullback = a_controller.pullback;
			if (!bounded) {
				pullback = {};
			} else {
				Policy::StepPullback(pullback, allowance, GetSettings().visibleOffset, [&](float a_distance, float a_visible) {
					std::uint64_t bytes = 0;
					for (const auto& texture : textures) {
						// A file that can no longer be read keeps the window it has.
						if (const auto resident = texture->residentTop.load(std::memory_order_acquire); resident != Policy::kNoWindow)
							bytes += texture->bytesFrom[texture->GaveUp() ? resident : WantedTop(*texture, a_distance, a_visible)];
					}
					return bytes;
				});
			}
			stats.distancePullback = pullback.distance;
			stats.visiblePullback = pullback.visible;

			struct Candidate
			{
				Texture* texture;
				std::uint32_t short_;
				std::uint64_t bytes;  // what an upgrade adds or a release frees
				bool visible;         // what is on screen decides its size
				bool onScreen;        // coarser than what is on screen wants
				bool due;             // a release that has done its wait
			};
			std::uint64_t committed = g_residentBytes.load(std::memory_order_relaxed);  // with what is on its way
			std::vector<Candidate> upgrades;
			std::vector<Candidate> downgrades;
			const auto now = NowMs();
			std::uint64_t upgradeBytes = 0;  // of what is on its way
			for (auto& texture : textures) {
				auto& t = *texture;
				const bool pinned = t.pinned.load(std::memory_order_relaxed);
				stats.pinned += pinned ? 1 : 0;
				const auto resident = t.residentTop.load(std::memory_order_acquire);
				const bool waits = t.failures.Waits(now);
				if (resident == Policy::kNoWindow) {
					t.wantedTop.store(t.baseTop, std::memory_order_relaxed);
					// Its first request came from whoever needs it (RequestBase).
					if (t.failures.Count() && !waits)
						Ask(t);
					continue;
				}
				const std::uint32_t wanted = WantedTop(t, pullback.distance, pullback.visible);
				t.wantedTop.store(wanted, std::memory_order_relaxed);
				stats.wantedBytes += t.bytesFrom[wanted];
				// A pinned texture's upgrade loads whatever the allowance says, like a visible one's, or its holder would wait forever.
				const bool visible = pinned || (std::isfinite(t.visibleFootprint) && VisibleTop(t, pullback.visible) <= DistanceTop(t, pullback.distance));
				if (visible) {
					stats.visibleBytes += t.bytesFrom[wanted];
					stats.behind += wanted < resident ? 1u : 0u;
				}

				if (t.building.load(std::memory_order_acquire)) {
					// A build that started loads the top it took then, whatever is wanted now. One that waits for its turn takes what is wanted.
					const auto started = t.buildTop.load(std::memory_order_acquire);
					const auto top = started == Policy::kNoWindow ? wanted : started;
					if (top < resident) {
						upgradeBytes += t.bytesFrom[top] - t.bytesFrom[resident];
						committed += t.bytesFrom[top] - t.bytesFrom[resident];
					} else if (Policy::Shows(pinned, resident, top)) {  // else the install drops it and nothing is freed
						committed -= std::min(committed, t.bytesFrom[resident] - t.bytesFrom[top]);
					}
					continue;
				}
				if (waits)
					continue;
				const auto action = Policy::Decide(resident, wanted, t.pace);
				if (action == Policy::Action::Upgrade)
					upgrades.push_back({ &t, resident - wanted, t.bytesFrom[wanted] - t.bytesFrom[resident], visible, visible || VisibleTop(t, pullback.visible) < resident, true });
				else if (wanted > resident)
					downgrades.push_back({ &t, 0, t.bytesFrom[resident] - t.bytesFrom[wanted], visible, false, action == Policy::Action::Downgrade });
			}
			// The largest first. Over the allowance none waits, until the use fits.
			std::sort(downgrades.begin(), downgrades.end(), [](const Candidate& a_a, const Candidate& a_b) { return a_a.bytes > a_b.bytes; });
			for (const auto& candidate : downgrades) {
				if (!candidate.due && committed <= allowance)
					continue;
				++stats.downgrades;
				committed -= std::min(committed, candidate.bytes);
				Ask(*candidate.texture);
			}
			// What is on screen first, then the furthest short. A texture on screen can get its size from a nearer object out of view that shares it.
			// What is on screen loads whatever the allowance says, since the controller already stepped it down as far as the setting lets it. Another
			// upgrade that does not fit is skipped, as a smaller one may still fit.
			std::sort(upgrades.begin(), upgrades.end(), [](const Candidate& a_a, const Candidate& a_b) {
				return a_a.onScreen != a_b.onScreen ? a_a.onScreen : a_a.short_ > a_b.short_;
			});
			const std::uint64_t rate = std::uint64_t(GetSettings().rateMB) << 20;
			// A tick's share, less what is still on its way: a slow disk holds the rest back.
			const std::uint64_t share = rate / 4;
			std::uint64_t uploadLeft = share - std::min(share, upgradeBytes);
			// Each has done its wait, so one that isn't started is chosen again at the next tick.
			for (const auto& candidate : upgrades)
				candidate.texture->pace.upgradeTicks = Policy::kSettleTicks;
			for (const auto& candidate : upgrades) {
				if (candidate.bytes > uploadLeft && uploadLeft != share)
					break;
				if (!candidate.visible && (candidate.bytes > allowance || committed > allowance - candidate.bytes))
					continue;
				uploadLeft -= std::min(uploadLeft, candidate.bytes);
				committed += candidate.bytes;
				++stats.upgrades;
				Ask(*candidate.texture);
			}
			finish(bounded);
		}

		org::async::SerializedTaskPump& TickLane()
		{
			// On the blocking lane, since it waits on the texture locks.
			static auto& lane = ::RenderGraph::Frame::MakeLane({ "texture streaming tick", ::RenderGraph::Frame::Executor::Streaming, org::async::TaskDispatch::Cpu }, [] {
				static Controller controller;
				Tick(controller);
			});
			return lane;
		}

		std::atomic<bool> g_demandAsked{ false };  // and not answered yet

		/** @brief Has a frame answer what the demand reads, and the answer runs the tick. While no frame answers, the next call runs it with the
		*  last answer. */
		void AskTick()
		{
			if (!g_demandAsked.exchange(true, std::memory_order_acq_rel)) {
				std::shared_lock lock(g_hooksMutex);
				if (g_askDemand)
					return g_askDemand();
			}
			(void)TickLane().Notify();
		}

		// What the tick decides by has no event: memory use, how long a size has been wanted, a rate a second, and how long a load has failed.
		void ScheduleTick()
		{
			const bool posted = ::RenderGraph::Frame::DetachAfter(kTick, ::RenderGraph::Frame::Executor::Coordinator, "texture streaming timer", [] {
				AskTick();
				ScheduleTick();
			});
			if (!posted)
				logger::error("[TextureStreaming] the scheduler refused the tick: no more windows are loaded or released");
		}

		void StartTicks()
		{
			if (!g_ticking.exchange(true))
				ScheduleTick();
		}

		// Without a renderer that schedules the windows (DCLF off), every first bind would load on the render thread.
		bool HasRenderer()
		{
			std::shared_lock lock(g_hooksMutex);
			return static_cast<bool>(g_scheduler.post);
		}
	}

	bool Enabled()
	{
		static const bool enabled = [] {
			const auto text = ::Switches::Value("CS_DCLF_TEX_STREAM");
			return text.empty() ? globals::features::textureStreaming.loaded : text != "0";
		}();
		return enabled;
	}

	bool Active() { return Enabled() && HasRenderer(); }

	void SetSettings(const Settings& a_settings)
	{
		std::scoped_lock lock(g_settingsMutex);
		g_settings = a_settings;
		g_settings.visibleOffset = std::clamp(g_settings.visibleOffset, 0.0f, Policy::kMaxVisibleOffset);
	}

	Settings GetSettings()
	{
		std::scoped_lock lock(g_settingsMutex);
		return g_settings;
	}

	RE::BSGraphics::Texture* LoadShell(RE::NiBinaryStream* a_stream, void* a_header, const std::string& a_name, bool a_plain)
	{
		if (!Enabled())
			return nullptr;
		const char* left = "a load the engine asked for in another way";
		if (a_plain) {
			if (HasRenderer()) {
				// Even if this one is left to the engine, since the tick's report says how many were.
				StartTicks();
				if (auto* block = MakeShell(a_stream, a_header, a_name, left))
					return block;
			} else {
				left = "loaded before the renderer could stream";
			}
		}
		g_passedThrough.fetch_add(1, std::memory_order_relaxed);
		Report::NoteLeft(a_name, left);
		return nullptr;
	}

	void EngineLoaded(const std::string& a_name, HRESULT a_result, RE::BSGraphics::Texture* a_texture)
	{
		if (!Enabled())
			return;
		if (FAILED(a_result)) {
			g_engineFailures.fetch_add(1, std::memory_order_relaxed);
			logger::warn("[TextureStreaming] the engine's load of {} failed: {:#x}", a_name, static_cast<std::uint32_t>(a_result));
		} else if (a_texture && a_texture->texture) {
			// No other thread has the texture yet.
			Util::SetResourceName(reinterpret_cast<ID3D11Resource*>(a_texture->texture), "%s", a_name.c_str());
		}
	}

	TextureId IdOf(const ID3D11ShaderResourceView* a_view)
	{
		const auto texture = FindShell(a_view);
		return texture ? texture->id : 0;
	}

	bool ShellViewOf(const ID3D11Resource* a_texture, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc, ID3D11ShaderResourceView** a_out, bool& a_exact)
	{
		*a_out = nullptr;
		a_exact = true;
		if (!Enabled() || !a_texture)
			return false;
		std::shared_lock lock(g_mutex);
		for (const auto& [key, texture] : g_shells) {
			if (texture->shellTexture != a_texture)
				continue;
			bool allowed = true;
			if (a_desc) {
				const auto& desc = texture->desc;
				const auto& mips = a_desc->Texture2D;
				const bool sameFormat = a_desc->Format == DXGI_FORMAT_UNKNOWN || a_desc->Format == desc.Format;
				allowed = a_desc->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && mips.MostDetailedMip < desc.MipLevels && mips.MipLevels != 0 &&
				          (mips.MipLevels == ~0u || mips.MipLevels <= desc.MipLevels - mips.MostDetailedMip) &&
				          (sameFormat || DirectX::MakeTypeless(a_desc->Format) == DirectX::MakeTypeless(desc.Format));
				a_exact = sameFormat && mips.MostDetailedMip == 0 && (mips.MipLevels == ~0u || mips.MipLevels == desc.MipLevels);
			}
			// A shell whose last reference is just gone waits in OnGone for this lock. The count tells, and it must not be released again.
			if (allowed && texture->shell->AddRef() > 1)
				*a_out = texture->shell;
			return true;
		}
		return false;
	}

	GraphWindow CurrentWindow(const ID3D11ShaderResourceView* a_shell)
	{
		const auto texture = FindShell(a_shell);
		if (!texture)
			return {};
		std::scoped_lock state(texture->stateMutex);
		if (!texture->graphWindow)
			return {};
		return { GraphWindows::IndexOf(*texture->graphWindow), texture->graphWindow };
	}

	bool BaseReady(const ID3D11ShaderResourceView* a_view)
	{
		const auto texture = FindShell(a_view);
		return !texture || texture->baseReady.load(std::memory_order_acquire);
	}

	bool TriesAgain(const ID3D11ShaderResourceView* a_view)
	{
		const auto texture = FindShell(a_view);
		return texture && !texture->GaveUp();
	}

	TexelState FileTexel(const ID3D11ShaderResourceView* a_view, std::array<float, 4>& a_out)
	{
		const auto texture = FindShell(a_view);
		if (!texture)
			return TexelState::NotStreamed;
		const auto state = texture->texelState.load(std::memory_order_acquire);
		if (state == TexelState::Ready)
			a_out = texture->texel;
		else if (state == TexelState::Pending && !texture->texelRequested.exchange(true, std::memory_order_acq_rel)) {
			if (!::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Streaming, "texture streaming texel", [texture] { ReadRequestedTexel(*texture); }))
				texture->texelRequested.store(false, std::memory_order_release);  // the next call asks again
		}
		return state;
	}

	void RequestBase(const ID3D11ShaderResourceView* a_view)
	{
		const auto texture = FindShell(a_view);
		if (texture && !texture->baseReady.load(std::memory_order_acquire))
			RequestFirst(*texture);
	}

	bool PinFull(const ID3D11ShaderResourceView* a_view, const char* a_holder)
	{
		const auto texture = FindShell(a_view);
		if (!texture || texture->failures.StopWaiting())
			return true;
		// Even when the full window is there, or the controller would shrink it once nothing on screen wants it.
		if (!texture->pinned.load(std::memory_order_acquire)) {
			std::scoped_lock state(texture->stateMutex);
			if (!texture->pinned.load(std::memory_order_relaxed))
				texture->pinnedBy.store(a_holder, std::memory_order_relaxed);
			texture->pinned.store(true, std::memory_order_release);
		}
		if (texture->residentTop.load(std::memory_order_acquire) == 0)
			return true;
		RequestFirst(*texture);
		// After a failure the tick asks, when it is time.
		if (!texture->failures.Count())
			Ask(*texture);
		return false;
	}

	std::shared_ptr<PendingWindow> BuildWindowAsync(TextureId a_id)
	{
		const auto texture = Find(a_id);
		return texture ? Build(texture) : nullptr;
	}

	void SetScheduler(Scheduler a_scheduler)
	{
		{
			std::unique_lock lock(g_hooksMutex);
			g_scheduler = std::move(a_scheduler);
		}
	}

	void SetWindowListener(std::function<void(const ID3D11ShaderResourceView*)> a_listener)
	{
		std::unique_lock lock(g_hooksMutex);
		g_windowListener = std::move(a_listener);
	}

	void SetDemandSource(std::function<void(DemandSink&)> a_source, std::function<void()> a_ask)
	{
		std::unique_lock lock(g_hooksMutex);
		g_demandSource = std::move(a_source);
		g_askDemand = std::move(a_ask);
	}

	void DemandReady()
	{
		if (g_demandAsked.exchange(false, std::memory_order_acq_rel))
			(void)TickLane().Notify();
	}

	bool Describe(const ID3D11ShaderResourceView* a_view, std::string& a_path, std::uint32_t& a_residentTop, std::uint32_t& a_wantedTop)
	{
		const auto texture = FindShell(a_view);
		if (!texture)
			return false;
		a_path = texture->path;
		a_residentTop = texture->residentTop.load(std::memory_order_acquire);
		a_wantedTop = texture->wantedTop.load(std::memory_order_relaxed);
		return true;
	}

	std::string DescribeState(const ID3D11ShaderResourceView* a_view)
	{
		const auto texture = FindShell(a_view);
		if (!texture)
			return {};
		std::scoped_lock state(texture->stateMutex);
		const auto resident = texture->residentTop.load(std::memory_order_acquire);
		auto text = resident == Policy::kNoWindow ? std::string("streamed, nothing loaded") :
		                                            std::format("streamed, loaded from mip {} of {}", resident, texture->desc.MipLevels);
		if (texture->pinned.load(std::memory_order_relaxed))
			text += ", pinned to full size";
		if (!texture->failure.empty())
			text += std::format(", last failure: {}", texture->failure);
		return text;
	}

	bool RequestDump(std::filesystem::path a_path, std::function<void(std::size_t)> a_done, const char* a_report)
	{
		if (!g_ticking.load(std::memory_order_acquire))
			return false;
		std::scoped_lock lock(g_dumpMutex);
		g_dumps.push_back({ std::move(a_path), std::move(a_done), a_report });
		return true;
	}

	std::uint64_t BaseWindowsBuilt() { return g_baseBuilds.load(std::memory_order_relaxed); }

	Stats GetStats()
	{
		Stats stats;
		if (const auto last = g_stats.Read())
			stats = *last;
		stats.withWindow = g_withWindow.load(std::memory_order_relaxed);
		stats.residentBytes = g_residentBytes.load(std::memory_order_relaxed);
		stats.fullBytes = g_fullBytes.load(std::memory_order_relaxed);
		stats.windowsBuilt = g_windowsBuilt.load(std::memory_order_relaxed);
		stats.loadFailures = g_loadFailures.load(std::memory_order_relaxed);
		stats.passedThrough = g_passedThrough.load(std::memory_order_relaxed);
		stats.engineFailures = g_engineFailures.load(std::memory_order_relaxed);
		return stats;
	}
}
