// The engine's static vertex and index buffers on ORG. See EngineBuffers.h.

#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/Engine.h"
#include "RenderGraph/Fatal.h"

#include "Utils/Switches.h"

#include "RenderGraph/BufferRefs.h"
#include <Render/FrameArena.h>

#include "EnginePorts/Buffers/BufferBacking.h"
#include "EnginePorts/Buffers/GeometryHistory.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/GuestDevice.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Align.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/ResourceUseDeclaration.h>
#include <Resources/RangePool.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/Buffers/VersionedBuffer.h>
#include <rhi.h>
#include <rhi_feature_info.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/Runtime/IUploadService.h>

#include <cstring>
#include <exception>
#include <string_view>

namespace RenderGraph::Engine::Buffers
{
	namespace detail
	{
		namespace
		{
			/** @brief Raw views load whole words, so a buffer is a whole number of them. */
			std::uint64_t WholeWords(std::uint64_t a_bytes) { return Util::AlignUp<std::uint64_t>(a_bytes, 4); }

			/** @brief The D3D11 buffer over a graph buffer. A failure is fatal. */
			winrt::com_ptr<ID3D11Buffer> Wrap(RenderGraphRuntime& a_runtime, org::Buffer& a_buffer, const D3D11_BUFFER_DESC& a_desc)
			{
				D3D11_BUFFER_DESC wrap{};
				wrap.ByteWidth = a_desc.ByteWidth;
				wrap.Usage = D3D11_USAGE_DEFAULT;
				wrap.BindFlags = a_desc.BindFlags;
				auto guest = a_runtime.WrapBuffer(a_buffer, wrap);
				if (!guest)
					RenderGraph::Fatal("engine buffers", fmt::format("'{}' could not be wrapped for D3D11", a_buffer.GetName()));
				return guest;
			}

			/**
			* @brief The ring's memory: ORG's choice for buffers the host writes every frame (video memory with resizable BAR, else
			* upload memory, where D3D11 drivers keep dynamic buffers too).
			*/
			rhi::HeapType RingHeap(org::GraphHost&)
			{
				return org::FrameArena::DeviceUploadHeap();
			}
		}

		std::optional<Backing> MakeBacking(const D3D11_BUFFER_DESC& a_desc, const char* a_name)
		{
			auto& runtime = RenderGraphRuntime::Get();
			auto* host = runtime.Host();
			if (!runtime.IsActive() || !host || !a_desc.ByteWidth)
				return std::nullopt;
			try {
				org::Resource::ScopedECSRegistrationSuppression suppressECS;
				const std::uint64_t bytes = WholeWords(a_desc.ByteWidth);
				auto buffer = org::Buffer::CreateShared(rhi::ContentLifetime::Transient, RingHeap(*host), bytes);
				buffer->SetName(a_name);
				void* data = nullptr;
				auto api = buffer->GetAPIResource();
				api.Map(&data);  // kept mapped for the buffer's life
				if (!data)
					RenderGraph::Fatal("engine buffers", "a ring chunk has no mapping");
				std::memset(static_cast<std::uint8_t*>(data) + a_desc.ByteWidth, 0, bytes - a_desc.ByteWidth);
				auto guest = Wrap(runtime, *buffer, a_desc);
				return Backing{ std::move(buffer), std::move(guest), static_cast<std::uint8_t*>(data) };
			} catch (const std::exception& e) {
				RenderGraph::Fatal("engine buffers", fmt::format("a ring chunk could not be made ({})", e.what()));
			}
		}

		winrt::com_ptr<ID3D11Buffer> GeometryView(const D3D11_BUFFER_DESC& a_desc, std::shared_ptr<org::RangeItem> a_item)
		{
			auto& runtime = RenderGraphRuntime::Get();
			const auto range = a_item->Current();
			const auto& name = range->Resource()->GetName();
			if (Native::Active())
				return Native::WrapGeometry(std::move(a_item), a_desc, name.c_str());
			if (range->Offset())
				RenderGraph::Fatal("engine buffers", fmt::format("'{}' starts at byte {}, and DXVK wraps a buffer from its first byte only", name, range->Offset()));
			auto guest = Wrap(runtime, *range->Resource(), a_desc);
			// DXVK's own context casts what it is given, so use a handle only where the engine's context unwraps it.
			if (Tripwire::GuestContextInstalled()) {
				Tripwire::Options options;
				options.name = name;
				options.geometry = std::move(a_item);
				return Tripwire::CreateBuffer(a_desc, std::move(options), guest.get());
			}
			if (!Tripwire::AttachGraphResource(guest.get(), {}, {}, std::move(a_item)))
				RenderGraph::Fatal("engine buffers", "a static buffer could not be tied to its DXVK buffer");
			return guest;
		}

		winrt::com_ptr<ID3D11Buffer> EngineView(const D3D11_BUFFER_DESC& a_desc, const Backing& a_backing, const char* a_name)
		{
			std::shared_ptr<org::Resource> graph = a_backing.buffer;
			// DXVK's own context casts what it is given, so use a handle only where the engine's context unwraps it.
			if (Tripwire::GuestContextInstalled()) {
				Tripwire::Options options;
				options.name = a_name;
				options.graph = std::move(graph);
				return Tripwire::CreateBuffer(a_desc, std::move(options), a_backing.guest.get());
			}
			if (!Tripwire::AttachGraphResource(a_backing.guest.get(), std::move(graph)))
				RenderGraph::Fatal("engine buffers", "an upload buffer could not be tied to its DXVK buffer");
			return a_backing.guest;
		}

		Counters& GetCounters()
		{
			static Counters counters;
			return counters;
		}
	}

	namespace
	{
		// The creator this thread runs, whose CreateBuffer calls are the engine's VB/IB. kCount outside every creator.
		thread_local detail::Creator creating = detail::Creator::kCount;
		// Who called the outermost creator: a plugin that has the engine build a mesh for it is named, not the engine.
		thread_local std::uintptr_t creatingFor = 0;

		struct CreatorScope
		{
			CreatorScope(detail::Creator a_creator, std::uintptr_t a_caller) :
				previous(creating)
			{
				if (previous == detail::Creator::kCount)
					creatingFor = a_caller;
				creating = a_creator;
				detail::CensusCreate(a_creator);
			}
			~CreatorScope() { creating = previous; }
			CreatorScope(const CreatorScope&) = delete;
			CreatorScope& operator=(const CreatorScope&) = delete;

			detail::Creator previous;
		};

		/** @brief A creator's detour. Signature is the engine function's; integer arguments pass through whole. */
		template <detail::Creator Id, class Signature>
		struct CreateGeometry;

		template <detail::Creator Id, class Result, class... Args>
		struct CreateGeometry<Id, Result(Args...)>
		{
			static Result thunk(Args... a_args)
			{
				const CreatorScope scope(Id, reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
				return func(a_args...);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using Arg = std::uint64_t;

		constexpr std::uint32_t kLargeIndexBuffer = 16u << 20;

		/** @brief What the pool's reports and the buffer's name call it: the creator's kind of geometry, and VB or IB. */
		const char* KindName(detail::Creator a_creator, bool a_vertex)
		{
			static constexpr const char* kNames[detail::kCreators][2] = {
				{ "TriShape IB", "TriShape VB" },
				{ "Built IB", "Built VB" },
				{ "Land IB", "Land VB" },
				{ "Partition IB", "Partition VB" },
				{ "Dynamic IB", "Dynamic VB" },
				{ "Built dynamic IB", "Built dynamic VB" },
				{ "Skin IB", "Skin VB" },
				{ "Shared IB", "Shared VB" },
				{ "Plugin IB", "Plugin VB" },
				{ "Merged skin IB", "Morphed skin VB" },
			};
			return kNames[static_cast<std::size_t>(a_creator)][a_vertex ? 1 : 0];
		}

		/** @brief DEFAULT or IMMUTABLE, one bind flag, no CPU access, contents given. */
		bool IsStaticGeometry(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data)
		{
			return a_data && a_data->pSysMem && a_desc.ByteWidth &&
			       (a_desc.Usage == D3D11_USAGE_DEFAULT || a_desc.Usage == D3D11_USAGE_IMMUTABLE) && !a_desc.CPUAccessFlags &&
			       !a_desc.MiscFlags && (a_desc.BindFlags == D3D11_BIND_VERTEX_BUFFER || a_desc.BindFlags == D3D11_BIND_INDEX_BUFFER);
		}

		/** @brief A static buffer's object in the geometry pool. Null while the graph has none. */
		std::shared_ptr<org::RangeItem> MakeItem(detail::Creator a_creator, const D3D11_BUFFER_DESC& a_desc, const void* a_contents, std::uintptr_t a_maker)
		{
			auto& runtime = RenderGraphRuntime::Get();
			auto* host = runtime.Host();
			auto* pool = runtime.GeometryPool();
			if (!host || !pool)
				return nullptr;
			const bool vertex = a_desc.BindFlags == D3D11_BIND_VERTEX_BUFFER;
			std::shared_ptr<org::RangeItem> item;
			try {
				// Also made on loader threads, but the host's world belongs to the render thread.
				org::Resource::ScopedECSRegistrationSuppression suppressECS;
				// Staged on this thread. The next graph submission copies it behind a full barrier before its own work, so the
				// submission that first draws the buffer finds it filled.
				auto& uploads = org::host::GetRuntime(*host).Uploads();
				if (!uploads)
					RenderGraph::Fatal("engine buffers", "the graph has no upload service");
				item = pool->Create(a_contents, a_desc.ByteWidth, KindName(a_creator, vertex), *uploads);
				GeometryHistory::Created(item, a_contents, a_maker);
			} catch (const std::exception& e) {
				RenderGraph::Fatal("engine buffers", fmt::format("a static buffer of {} bytes could not be made ({})", a_desc.ByteWidth, e.what()));
			}
			if (!vertex && a_desc.ByteWidth > kLargeIndexBuffer) {
				static Util::OnceFlag logged;
				if (logged.First())
					logger::warn("[ORG] engine buffers: {} is an index buffer of {} bytes, larger than any the game ships; later ones are not logged", item->Kind(),
						a_desc.ByteWidth);
			}
			return item;
		}

		void CountServed(detail::Creator a_creator, std::uint32_t a_bytes)
		{
			auto& counters = detail::GetCounters();
			counters.created.fetch_add(1, std::memory_order_relaxed);
			counters.createdBytes.fetch_add(a_bytes, std::memory_order_relaxed);
			counters.servedBy[static_cast<std::size_t>(a_creator)].fetch_add(1, std::memory_order_relaxed);
		}

		winrt::com_ptr<ID3D11Buffer> MakeStatic(detail::Creator a_creator, const D3D11_BUFFER_DESC& a_desc, const void* a_contents)
		{
			auto item = MakeItem(a_creator, a_desc, a_contents, creatingFor);
			if (!item)
				return nullptr;
			auto view = detail::GeometryView(a_desc, std::move(item));
			if (view)
				CountServed(a_creator, a_desc.ByteWidth);
			return view;
		}

		/**
		* @brief Gives another plugin's static buffer a copy in the geometry pool. Plugins that reshape a mesh (foliage that bends, hair
		* trimmed under a helmet) make a buffer of their own and store it into the engine's TriShape. The plugin may also draw with the
		* buffer on its own context, so it keeps the one its device made, and the copy hangs on that one for Resolve to find.
		*/
		void AttachPluginCopy(ID3D11Buffer* a_buffer, const D3D11_BUFFER_DESC& a_desc, const void* a_contents, std::uintptr_t a_maker)
		{
			auto item = MakeItem(detail::Creator::Plugin, a_desc, a_contents, a_maker);
			if (item && Tripwire::AttachGraphResource(a_buffer, {}, {}, std::move(item)))
				CountServed(detail::Creator::Plugin, a_desc.ByteWidth);
		}

		/** @brief DXVK's CreateBuffer. A geometry creator's VB and IB are made on ORG, and a plugin's get a copy there. */
		struct Device_CreateBuffer
		{
			static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* a_this, const D3D11_BUFFER_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data,
				ID3D11Buffer** a_buffer)
			{
				// The handle judges the plugin that called, not this detour (ForeignDraws).
				const Tripwire::ForeignDraws::OuterCaller outer(_ReturnAddress());
				const auto creator = creating;
				if (creator != detail::Creator::kCount && a_buffer && a_desc && IsStaticGeometry(*a_desc, a_data)) {
					if (auto made = MakeStatic(creator, *a_desc, a_data->pSysMem)) {
						detail::CensusBuffer(creator, true);
						*a_buffer = made.detach();
						return S_OK;
					}
					detail::CensusBuffer(creator, false);
					detail::GetCounters().fallbacks.fetch_add(1, std::memory_order_relaxed);
				}
				const HRESULT result = func(a_this, a_desc, a_data, a_buffer);
				if (creator == detail::Creator::kCount && SUCCEEDED(result) && a_buffer && *a_buffer && a_desc && IsStaticGeometry(*a_desc, a_data) &&
					Tripwire::ForeignDraws::IsForeign(_ReturnAddress()))
					AttachPluginCopy(*a_buffer, *a_desc, a_data->pSysMem, reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	winrt::com_ptr<ID3D11Buffer> CreateOwnGeometry(bool a_index, const void* a_data, std::uint32_t a_bytes)
	{
		const D3D11_BUFFER_DESC desc{ .ByteWidth = a_bytes, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = static_cast<UINT>(a_index ? D3D11_BIND_INDEX_BUFFER : D3D11_BIND_VERTEX_BUFFER) };
		return MakeStatic(detail::Creator::SkinMesh, desc, a_data);
	}

	void InstallGameHooks()
	{
		if (!Engine::GraphMode())
			return;
		logger::info("[ORG] engine buffers: hooking the geometry creators and the dynamic ring");
		using enum detail::Creator;
		// Every engine function that calls the device's CreateBuffer for a vertex or index buffer. Utility::CreateTriShape and
		// CreateDynamicTriShape (SE 75659/75660, AE 77465/77466) build their arrays and call the two FromMemory creators, so
		// those cover them. The argument counts are the engine's: 77293's facade thunk passes six.
		stl::detour_thunk<CreateGeometry<TriShape, void*(Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75473, 77259));
		stl::detour_thunk<CreateGeometry<TriShapeFromMemory, void*(Arg, Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75474, 77260));
		stl::detour_thunk<CreateGeometry<LandTriShape, void*(Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75475, 77261));
		stl::detour_thunk<CreateGeometry<SharedVertices, void*(Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75476, 77262));
		stl::detour_thunk<CreateGeometry<DynamicData, void*(Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75481, 77268));
		stl::detour_thunk<CreateGeometry<DynamicFromMemory, void*(Arg, Arg, Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75482, 77269));
		stl::detour_thunk<CreateGeometry<SharedVertexBuffer, void*(Arg, Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75502, 77293));
		stl::detour_thunk<CreateGeometry<IndexBuffer, void*(Arg, Arg, Arg)>>(REL::RelocationID(75503, 77294));
		detail::InstallRingHooks();
		detail::InstallCensusHooks();
	}

	void InstallDeviceHooks(ID3D11Device* a_device)
	{
		if (!Engine::GraphMode() || !a_device)
			return;
		stl::detour_vfunc<3, Device_CreateBuffer>(a_device);
	}

	void EndFrame()
	{
		if (!Engine::GraphMode())
			return;
		detail::ReleaseEndedFrames();
		detail::CensusFrame();
		GeometryHistory::EndFrame();
	}

	bool Owns(ID3D11Buffer* a_buffer)
	{
		return a_buffer && Engine::GraphMode() &&
		       (Tripwire::GeometryOf(a_buffer) || std::dynamic_pointer_cast<org::Buffer>(Tripwire::GraphResourceOf(a_buffer)));
	}

	void DeclareRingRead(org::RenderPassBuilder& a_builder)
	{
		if (!Engine::GraphMode())
			return;
		const auto& ring = detail::RingVersions();
		if (!ring)
			return;
		// No latch, since a frame reads several chunks.
		DeclaredRefs unchecked;
		(void)DeclareLateRef(a_builder, ring, RefAccess::Read, "Engine::DynamicRing", nullptr, unchecked);
	}

	bool WriteGeometry(ID3D11Buffer* a_buffer, std::uint64_t a_offset, const void* a_data, std::uint64_t a_size)
	{
		if (!a_buffer || !a_data || !a_size || !Engine::GraphMode())
			return false;
		const auto item = Tripwire::GeometryOf(a_buffer);
		auto* host = RenderGraphRuntime::Get().Host();
		if (!item || !host || a_offset > item->Bytes() || a_size > item->Bytes() - a_offset)
			return false;
		auto& uploads = org::host::GetRuntime(*host).Uploads();
		if (!uploads)
			return false;
		org::RangePool::Write(item, a_offset, a_data, a_size, *uploads);
		return true;
	}

	std::uint64_t ContentsOf(ID3D11Buffer* a_buffer)
	{
		const auto item = a_buffer && Engine::GraphMode() ? Tripwire::GeometryOf(a_buffer) : nullptr;
		return item ? item->Contents() : 0;
	}

	std::optional<Direct> Resolve(ID3D11Buffer* a_buffer)
	{
		if (!a_buffer || !Engine::GraphMode())
			return std::nullopt;
		if (const auto item = Tripwire::GeometryOf(a_buffer)) {
			auto range = item->Current();
			Direct direct;
			// The object's own bytes. The range's can be more.
			direct.size = detail::WholeWords(item->Bytes());
			direct.address = range->Address();
			direct.ref = ToBufferRef(range->Ref());
			direct.contents = item->Contents();
			direct.range = std::move(range);
			return direct;
		}
		// The engine's other graph buffers are the dynamic ring's chunks.
		const auto buffer = std::dynamic_pointer_cast<org::Buffer>(Tripwire::GraphResourceOf(a_buffer));
		if (!buffer)
			return std::nullopt;
		const auto api = buffer->GetAPIResource();
		if (!api)
			return std::nullopt;
		Direct direct;
		direct.size = buffer->GetBufferSize();
		if (auto* host = RenderGraphRuntime::Get().Host()) {
			direct.address = org::host::Device(*host).GetBufferDeviceAddress({ api.GetHandle(), 0 });
			// Every pass that reads a ring ref must declare the ring with DeclareRingRead.
			direct.ref = DeclaredRefOf(*buffer);
		}
		return direct;
	}

	Stats GetStats()
	{
		const auto& counters = detail::GetCounters();
		Stats stats;
		stats.created = counters.created.load(std::memory_order_relaxed);
		stats.createdBytes = counters.createdBytes.load(std::memory_order_relaxed);
		stats.fallbacks = counters.fallbacks.load(std::memory_order_relaxed);
		stats.ringChunks = counters.ringChunks.load(std::memory_order_relaxed);
		stats.ringActive = counters.ringActive.load(std::memory_order_relaxed);
		return stats;
	}
}

