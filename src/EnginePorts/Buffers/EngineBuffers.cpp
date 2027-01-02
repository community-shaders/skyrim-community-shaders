
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/MemoryWait.h"

#include "RenderGraph/BufferRefs.h"

#include "EnginePorts/Buffers/BufferBacking.h"
#include "EnginePorts/Buffers/PluginGeometry.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Globals.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "State.h"
#include "Utils/Align.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Runtime.h>
#include <Render/ResourceUseDeclaration.h>
#include <Render/Runtime/IUploadService.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/RangePool.h>
#include <rhi.h>
#include <rhi_feature_info.h>

#include <cstring>
#include <exception>
#include <string_view>

#define XXH_INLINE_ALL
#include <xxhash.h>

namespace RenderGraph::Engine::Buffers
{
	namespace
	{
		// The creator this thread runs, whose CreateBuffer calls are the engine's VB/IB.
		thread_local detail::Creator creating = detail::Creator::kCount;
		// The outermost creator's caller: a plugin that has the engine build a mesh is named, not the engine.
		thread_local std::uintptr_t creatingFor = 0;

		struct CreatorScope
		{
			CreatorScope(detail::Creator a_creator, std::uintptr_t a_caller) :
				previous(creating)
			{
				if (previous == detail::Creator::kCount)
					creatingFor = a_caller;
				creating = a_creator;
			}
			~CreatorScope() { creating = previous; }
			CreatorScope(const CreatorScope&) = delete;
			CreatorScope& operator=(const CreatorScope&) = delete;

			detail::Creator previous;
		};

		/** @brief A creator's detour. Integer arguments pass through whole. */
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

		/** @brief For the pool's reports and the buffer's name. */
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

		bool IsStaticGeometry(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data)
		{
			return a_data && a_data->pSysMem && a_desc.ByteWidth &&
			       (a_desc.Usage == D3D11_USAGE_DEFAULT || a_desc.Usage == D3D11_USAGE_IMMUTABLE) && !a_desc.CPUAccessFlags &&
			       !a_desc.MiscFlags && (a_desc.BindFlags == D3D11_BIND_VERTEX_BUFFER || a_desc.BindFlags == D3D11_BIND_INDEX_BUFFER);
		}

		/** @brief Null while the graph has no geometry pool. */
		std::shared_ptr<org::RangeItem> MakeItem(detail::Creator a_creator, const D3D11_BUFFER_DESC& a_desc, const void* a_contents, std::uintptr_t a_maker)
		{
			auto& runtime = RenderGraphRuntime::Get();
			auto* host = runtime.Host();
			auto* pool = runtime.GeometryPool();
			if (!host || !pool)
				return nullptr;
			const bool vertex = (a_desc.BindFlags & D3D11_BIND_VERTEX_BUFFER) != 0;
			std::shared_ptr<org::RangeItem> item;
			try {
				// Loader threads come here too, but the host's world belongs to the render thread.
				org::Resource::ScopedECSRegistrationSuppression suppressECS;
				// The next graph submission copies it behind a full barrier before its own work, so its first draw finds the buffer filled.
				auto& uploads = org::host::GetRuntime(*host).Uploads();
				if (!uploads)
					RenderGraph::Fatal("engine buffers", "the graph has no upload service");
				const char* const kind = KindName(a_creator, vertex);
				const auto* state = globals::state;
				const auto origin = std::make_shared<const Origin>(Origin{ .checksum = Checksum(a_contents, a_desc.ByteWidth), .bytes = a_desc.ByteWidth, .frame = state ? static_cast<std::uint32_t>(state->frameCountAtomic.load(std::memory_order_relaxed)) : 0u, .maker = a_maker });
				item = WithMemory(kind, MemoryNeed::Must, [&] { return pool->Create(a_contents, a_desc.ByteWidth, kind, *uploads, origin); });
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

		/** @brief A native handle that holds the pool's object. Null while the graph has no geometry pool. */
		winrt::com_ptr<ID3D11Buffer> MakeStatic(detail::Creator a_creator, const D3D11_BUFFER_DESC& a_desc, const void* a_contents, std::uintptr_t a_maker)
		{
			auto item = MakeItem(a_creator, a_desc, a_contents, a_maker);
			if (!item)
				return nullptr;
			const std::string name = item->Current()->Resource()->GetName();
			return Native::WrapGeometry(std::move(item), a_desc, name.c_str());
		}

		/**
		* @brief Plugins that reshape a mesh store a buffer of their own into the engine's TriShape. The plugin may also draw with it on its own
		* context, so it keeps the one its device made, and the pool copy hangs on that one for Resolve to find.
		*/
		void FollowPluginBuffer(ID3D11Buffer* a_buffer, const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, std::uintptr_t a_maker)
		{
			const void* const contents = a_data ? a_data->pSysMem : nullptr;
			// A staging buffer can hold what the plugin copies into a mesh's.
			if (!PluginGeometry::Followed(a_desc) && a_desc.Usage != D3D11_USAGE_STAGING)
				return;
			// A buffer the plugin can map is often an overlay's, so it gets a pool copy only once the scene asks for it.
			if (contents && a_desc.Usage != D3D11_USAGE_DYNAMIC && a_desc.Usage != D3D11_USAGE_STAGING)
				detail::MakePluginItem(a_buffer, a_desc, contents, a_maker);
			else
				PluginGeometry::Created(a_buffer, a_desc, contents);
		}

		/** @brief A geometry creator's VB and IB are made on ORG, and a plugin's get a copy there. */
		struct Device_CreateBuffer
		{
			static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* a_this, const D3D11_BUFFER_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data,
				ID3D11Buffer** a_buffer)
			{
				// The handle judges the plugin that called, not this detour (ForeignDraws).
				const Tripwire::ForeignDraws::OuterCaller outer(_ReturnAddress());
				const auto creator = creating;
				if (creator != detail::Creator::kCount && a_buffer && a_desc && IsStaticGeometry(*a_desc, a_data)) {
					if (auto made = MakeStatic(creator, *a_desc, a_data->pSysMem, creatingFor)) {
						*a_buffer = made.detach();
						return S_OK;
					}
				}
				const HRESULT result = func(a_this, a_desc, a_data, a_buffer);
				if (creator == detail::Creator::kCount && SUCCEEDED(result) && a_buffer && *a_buffer && a_desc && Tripwire::ForeignDraws::IsForeign(_ReturnAddress()))
					FollowPluginBuffer(*a_buffer, *a_desc, a_data, reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	std::shared_ptr<org::RangeItem> detail::MakePluginItem(ID3D11Buffer* a_buffer, const D3D11_BUFFER_DESC& a_desc, const void* a_contents, std::uintptr_t a_maker)
	{
		auto item = MakeItem(Creator::Plugin, a_desc, a_contents, a_maker);
		if (!item || !Tripwire::AttachGraphResource(a_buffer, {}, {}, item))
			return nullptr;
		return item;
	}

	winrt::com_ptr<ID3D11Buffer> CreateOwnGeometry(bool a_index, const void* a_data, std::uint32_t a_bytes)
	{
		const D3D11_BUFFER_DESC desc{ .ByteWidth = a_bytes, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = static_cast<UINT>(a_index ? D3D11_BIND_INDEX_BUFFER : D3D11_BIND_VERTEX_BUFFER) };
		return MakeStatic(detail::Creator::SkinMesh, desc, a_data, 0);
	}

	void InstallGameHooks()
	{
		logger::info("[ORG] engine buffers: hooking the geometry creators");
		using enum detail::Creator;
		// Every engine function that calls the device's CreateBuffer for a vertex or index buffer. Utility::CreateTriShape and
		// CreateDynamicTriShape call the two FromMemory creators. The argument counts are the engine's: 77293's facade thunk passes six.
		stl::detour_thunk<CreateGeometry<TriShape, void*(Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75473, 77259));
		stl::detour_thunk<CreateGeometry<TriShapeFromMemory, void*(Arg, Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75474, 77260));
		stl::detour_thunk<CreateGeometry<LandTriShape, void*(Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75475, 77261));
		stl::detour_thunk<CreateGeometry<SharedVertices, void*(Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75476, 77262));
		stl::detour_thunk<CreateGeometry<DynamicData, void*(Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75481, 77268));
		stl::detour_thunk<CreateGeometry<DynamicFromMemory, void*(Arg, Arg, Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75482, 77269));
		stl::detour_thunk<CreateGeometry<SharedVertexBuffer, void*(Arg, Arg, Arg, Arg, Arg, Arg)>>(REL::RelocationID(75502, 77293));
		stl::detour_thunk<CreateGeometry<IndexBuffer, void*(Arg, Arg, Arg)>>(REL::RelocationID(75503, 77294));
		detail::InstallTriShapeReleaseHook();
	}

	void InstallDeviceHooks(ID3D11Device* a_device)
	{
		if (!a_device)
			return;
		stl::detour_vfunc<3, Device_CreateBuffer>(a_device);
	}

	std::uint64_t Checksum(const void* a_data, std::size_t a_bytes) { return XXH3_64bits(a_data, a_bytes); }

	const Origin* OriginOf(const org::Range* a_range)
	{
		const auto* origin = a_range ? a_range->Origin() : nullptr;
		return origin ? static_cast<const Origin*>(origin->note.get()) : nullptr;
	}

	bool WriteGeometry(ID3D11Buffer* a_buffer, std::uint64_t a_offset, const void* a_data, std::uint64_t a_size)
	{
		if (!a_buffer || !a_data || !a_size)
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
		const auto item = a_buffer ? Tripwire::GeometryOf(a_buffer) : nullptr;
		return item ? item->Contents() : 0;
	}

	std::optional<Direct> Resolve(ID3D11Buffer* a_buffer)
	{
		if (!a_buffer)
			return std::nullopt;
		auto item = Tripwire::GeometryOf(a_buffer);
		if (!item)
			item = PluginGeometry::Want(a_buffer);
		if (!item)
			return std::nullopt;
		auto range = item->Current();
		Direct direct;
		// Raw views load whole words. The range's size can be more.
		direct.size = Util::AlignUp<std::uint64_t>(item->Bytes(), 4);
		direct.address = range->Address();
		direct.ref = ToBufferRef(range->Ref());
		direct.contents = item->Contents();
		direct.range = std::move(range);
		return direct;
	}
}
