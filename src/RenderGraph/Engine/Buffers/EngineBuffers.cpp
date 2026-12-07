// The engine's static vertex and index buffers on ORG. See EngineBuffers.h.

#include "RenderGraph/Engine/Buffers/EngineBuffers.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Fatal.h"

#include "Utils/Switches.h"

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/BufferRefs.h"

#include "RenderGraph/Engine/Buffers/BufferBacking.h"
#include "RenderGraph/Engine/Tripwire/ForeignDraws.h"
#include "RenderGraph/Engine/Tripwire/GuestDevice.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "Utils/Align.h"

#include <OpenRenderGraph/GraphHost.h>
#include <Render/ResourceUseDeclaration.h>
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
			UINT WholeWords(UINT a_bytes) { return Util::AlignUp<UINT>(a_bytes, 4); }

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
			* @brief The ring's memory: device-local memory the CPU writes (D3D12's GPU upload heap, or resizable BAR) where the device
			* has it, else upload memory, where D3D11 drivers keep dynamic buffers too.
			*/
			rhi::HeapType RingHeap(org::GraphHost& a_host)
			{
				static const rhi::HeapType heap = [&] {
					ResourceAllocationFeatureInfo allocation{};
					const bool deviceLocal = a_host.Device().QueryFeatureInfo(&allocation.header) == rhi::Result::Ok && allocation.gpuUploadHeapSupported;
					logger::info("[ORG] engine buffers: the dynamic ring is in {} memory", deviceLocal ? "device-local host-visible" : "upload");
					return deviceLocal ? rhi::HeapType::GPUUpload : rhi::HeapType::Upload;
				}();
				return heap;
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
				const UINT bytes = WholeWords(a_desc.ByteWidth);
				auto buffer = org::Buffer::CreateShared(RingHeap(*host), bytes);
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

		std::optional<Backing> MakeStaticBacking(const D3D11_BUFFER_DESC& a_desc, const void* a_contents, const char* a_name)
		{
			auto& runtime = RenderGraphRuntime::Get();
			auto* host = runtime.Host();
			if (!runtime.IsActive() || !host || !a_desc.ByteWidth)
				return std::nullopt;
			try {
				// Also made on loader threads, but the host's world belongs to the render thread.
				org::Resource::ScopedECSRegistrationSuppression suppressECS;
				const UINT bytes = WholeWords(a_desc.ByteWidth);
				auto buffer = org::Buffer::CreateShared(rhi::HeapType::DeviceLocal, bytes);
				buffer->SetName(a_name);
				// Staged on this thread. The next graph submission copies it behind a full barrier before its own work, so the
				// submission that first draws the buffer finds it filled.
				auto& uploads = host->GetRuntime().Uploads();
				if (!uploads)
					RenderGraph::Fatal("engine buffers", "the graph has no upload service");
				const auto target = org::runtime::UploadTarget::FromShared(buffer);
				uploads->UploadData(a_contents, a_desc.ByteWidth, target, 0, __FILE__, __LINE__);
				if (bytes > a_desc.ByteWidth) {
					static constexpr std::uint32_t kZero = 0;
					uploads->UploadData(&kZero, bytes - a_desc.ByteWidth, target, a_desc.ByteWidth, __FILE__, __LINE__);
				}
				auto guest = Wrap(runtime, *buffer, a_desc);
				return Backing{ std::move(buffer), std::move(guest), nullptr };
			} catch (const std::exception& e) {
				RenderGraph::Fatal("engine buffers", fmt::format("a static buffer could not be made ({})", e.what()));
			}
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

		struct CreatorScope
		{
			explicit CreatorScope(detail::Creator a_creator) :
				previous(creating)
			{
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
				const CreatorScope scope(Id);
				return func(a_args...);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using Arg = std::uint64_t;

		/** @brief The ORG buffer's name: the creator's kind of geometry, and VB or IB. */
		const char* BufferName(detail::Creator a_creator, bool a_vertex)
		{
			static constexpr const char* kNames[detail::kCreators][2] = {
				{ "Engine::TriShape IB", "Engine::TriShape VB" },
				{ "Engine::Built IB", "Engine::Built VB" },
				{ "Engine::Land IB", "Engine::Land VB" },
				{ "Engine::Partition IB", "Engine::Partition VB" },
				{ "Engine::Dynamic IB", "Engine::Dynamic VB" },
				{ "Engine::Built dynamic IB", "Engine::Built dynamic VB" },
				{ "Engine::Skin IB", "Engine::Skin VB" },
				{ "Engine::Shared IB", "Engine::Shared VB" },
			};
			return kNames[static_cast<std::size_t>(a_creator)][a_vertex ? 1 : 0];
		}

		/** @brief DEFAULT, one bind flag, no CPU access, contents given. */
		bool IsStaticGeometry(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data)
		{
			return a_data && a_data->pSysMem && a_desc.ByteWidth && a_desc.Usage == D3D11_USAGE_DEFAULT && !a_desc.CPUAccessFlags &&
			       !a_desc.MiscFlags && (a_desc.BindFlags == D3D11_BIND_VERTEX_BUFFER || a_desc.BindFlags == D3D11_BIND_INDEX_BUFFER);
		}

		winrt::com_ptr<ID3D11Buffer> MakeStatic(detail::Creator a_creator, const D3D11_BUFFER_DESC& a_desc, const void* a_contents)
		{
			const char* name = BufferName(a_creator, a_desc.BindFlags == D3D11_BIND_VERTEX_BUFFER);
			auto backing = detail::MakeStaticBacking(a_desc, a_contents, name);
			if (!backing)
				return nullptr;
			auto view = detail::EngineView(a_desc, *backing, name);
			if (view) {
				// Filled once and bound VB or IB only, so immutable from here.
				if (RenderGraph::UndeclaredAccess::On())
					RenderGraph::UndeclaredAccess::NoteImmutable(backing->buffer);
				auto& counters = detail::GetCounters();
				counters.created.fetch_add(1, std::memory_order_relaxed);
				counters.createdBytes.fetch_add(a_desc.ByteWidth, std::memory_order_relaxed);
				counters.servedBy[static_cast<std::size_t>(a_creator)].fetch_add(1, std::memory_order_relaxed);
			}
			return view;
		}

		/** @brief DXVK's CreateBuffer. A geometry creator's VB and IB are made on ORG. */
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
				return func(a_this, a_desc, a_data, a_buffer);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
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
	}

	bool Owns(ID3D11Buffer* a_buffer)
	{
		return a_buffer && Engine::GraphMode() && std::dynamic_pointer_cast<org::Buffer>(Tripwire::GraphResourceOf(a_buffer)) != nullptr;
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

	std::optional<Direct> Resolve(ID3D11Buffer* a_buffer)
	{
		if (!a_buffer || !Engine::GraphMode())
			return std::nullopt;
		const auto buffer = std::dynamic_pointer_cast<org::Buffer>(Tripwire::GraphResourceOf(a_buffer));
		if (!buffer)
			return std::nullopt;
		const auto api = buffer->GetAPIResource();
		rhi::VulkanResourceInfo info{};
		if (!rhi::vulkan::get_resource_info(api, info) || !info.resource)
			return std::nullopt;
		Direct direct;
		direct.vkBuffer = reinterpret_cast<std::uint64_t>(rhi::vulkan::from_native_void<VkBuffer>(info.resource));
		direct.size = buffer->GetBufferSize();
		if (auto* host = RenderGraphRuntime::Get().Host()) {
			direct.address = host->Device().GetBufferDeviceAddress({ api.GetHandle(), 0 });
			if (detail::IsRingChunk(buffer.get())) {
				// Every pass that reads a ring ref must declare the ring with DeclareRingRead.
				direct.ref = DeclaredRefOf(*buffer);
			} else {
				// Static geometry was noted immutable at creation.
				direct.ref = BufferRefOf(*buffer);
			}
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

