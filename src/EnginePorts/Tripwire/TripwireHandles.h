#pragma once

// The handle classes, for the tripwire's own files. Ports use Tripwire.h.

#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "EnginePorts/Tripwire/TripwireInterfaces.inl"

#include <array>
#include <atomic>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <shared_mutex>
#include <type_traits>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::Tripwire
{
	namespace Detail
	{
		extern std::atomic<const NativeServices*> nativeServices;
		inline const NativeServices& Services() { return *nativeServices.load(std::memory_order_acquire); }
	}

	/** @brief Immutable; Retarget swaps in a new one. */
	struct HandleState
	{
		std::shared_ptr<org::Resource> graph;
		std::shared_ptr<const void> owner;
		std::shared_ptr<org::RangeItem> geometry;
	};

	class HandleCore
	{
	public:
		HandleCore() = default;
		HandleCore(const HandleCore&) = delete;
		HandleCore& operator=(const HandleCore&) = delete;
		~HandleCore();

		/** @brief Set once by the factory, before the handle is handed out. */
		void Init(Kind a_kind, Options&& a_options, IUnknown* a_wrap);

		/** @brief Whether to forward the call. Records one that is not. */
		bool Enter(const char* a_method, const void* a_caller) const
		{
			const bool forward = Wrapped() != nullptr;
			if (!forward)
				Record(a_method, a_caller);
			return forward;
		}

		/** @brief A context call that reaches nothing. */
		void Trip(std::uint16_t a_slot, const char* a_method, void* a_caller) const;

		/** @brief Logs a call that failed, once per caller (PluginGaps). a_method is a string literal. */
		void Record(const char* a_method, const void* a_caller, std::string_view a_detail = {}) const;

		std::string Name() const;
		void SetName(std::string a_name);

		/**
		* @brief The wrapped object, which Retarget may swap. The old one is freed once the GPU finished the work submitted by
		* then. That is a grace period and not a hold, enough for a reader that takes its reference in a few instructions. A thread suspended for
		* several frames in between would read freed memory, so don't keep the raw pointer.
		*/
		IUnknown* Wrapped() const { return wrapped.load(std::memory_order_acquire); }
		std::shared_ptr<org::Resource> Graph() const { return Held(&HandleState::graph); }
		std::shared_ptr<org::RangeItem> Geometry() const { return Held(&HandleState::geometry); }
		std::shared_ptr<const void> Owner() const { return Held(&HandleState::owner); }

		Kind kind = Kind::Count;
		std::atomic<ULONG> refs{ 1 };
		std::atomic<IUnknown*> wrapped{ nullptr };
		/** @brief Null when the handle has no graph resource, geometry object or owner. */
		std::atomic<const HandleState*> state{ nullptr };
		/** @brief Nothing is behind the handle. */
		std::atomic<bool> unbacked{ false };

		/** @brief One entry of a native handle's private data: an interface or bytes. */
		struct PrivateData
		{
			GUID guid{};
			winrt::com_ptr<IUnknown> held;
			std::vector<std::uint8_t> bytes;
		};
		std::vector<PrivateData> privateData;
		std::mutex privateLock;

	private:
		template <class T>
		std::shared_ptr<T> Held(std::shared_ptr<T> HandleState::* a_member) const
		{
			const auto* current = state.load(std::memory_order_acquire);
			return current ? current->*a_member : nullptr;
		}

		mutable std::shared_mutex nameLock;
		std::string name;
	};

	namespace Detail
	{
		template <class R>
		R Failure()
		{
			if constexpr (std::is_void_v<R>)
				return;
			else if constexpr (std::is_same_v<R, HRESULT>)
				return E_FAIL;
			else
				return R{};
		}

		template <class T>
		void Zero(T* a_out)
		{
			if (a_out)
				*a_out = T{};
		}

		template <class T, class N>
		void ZeroN(T* a_out, N a_count)
		{
			if (a_out)
				for (N i = 0; i < a_count; ++i)
					a_out[i] = T{};
		}

		template <class T>
		void ZeroAt(T* a_out, const UINT* a_count)
		{
			if (a_out && a_count)
				ZeroN(a_out, *a_count);
		}

		/** @brief a_object with a reference, or null. */
		template <class T>
		void Give(T* a_object, T** a_out)
		{
			if (!a_out)
				return;
			if (a_object)
				a_object->AddRef();
			*a_out = a_object;
		}

		inline void ZeroBytes(void* a_out, UINT a_size)
		{
			if (a_out && a_size)
				std::memset(a_out, 0, a_size);
		}

		struct CallSite
		{
			std::uint16_t slot = 0;
			const char* method = nullptr;
			void* caller = nullptr;
		};

		/** @brief Records a call that nothing answers, and zeroes its outputs. */
		template <class... Out>
		HRESULT Fail(const HandleCore& a_core, const CallSite& a_site, Out*... a_outs)
		{
			a_core.Record(a_site.method, a_site.caller);
			(Zero(a_outs), ...);
			return E_FAIL;
		}

		/** @brief So IsHandle recognises the class. A kind's first registration also copies its vtable, before a plugin can reach a handle of it. */
		void RegisterHandleClass(Kind a_kind, const void* a_vtable, HandleCore* (*a_core)(void*), std::size_t a_slots);

		/**
		 * @brief The caller to judge a call by, from its return address. Another plugin may patch a slot of the device's or the context's vtable, or
		 * detour CS's method there. Every call through the slot then returns into the patch, so the engine's and CS's own would be judged as that
		 * plugin's. For an a_caller inside such a patch this is the patch's own caller, the next frame up the stack, else a_caller. A repeat call
		 * from another plugin costs a lookup. Any thread.
		 */
		const void* ThroughPatches(const void* a_caller);

		HandleCore* CoreOf(const void* a_object);

		/** @brief Calls a_use with the resource's description and the device's create function for its kind. False for an unknown kind. */
		template <class Use>
		bool WithDescription(ID3D11Resource* a_resource, Use&& a_use)
		{
			const auto describe = [&]<class Kind, class Desc>(HRESULT (STDMETHODCALLTYPE ID3D11Device::*a_create)(const Desc*, const D3D11_SUBRESOURCE_DATA*, Kind**)) -> bool {
				Desc desc{};
				static_cast<Kind*>(a_resource)->GetDesc(&desc);
				return a_use(desc, a_create);
			};
			D3D11_RESOURCE_DIMENSION dimension{};
			a_resource->GetType(&dimension);
			switch (dimension) {
			case D3D11_RESOURCE_DIMENSION_BUFFER:
				return describe(&ID3D11Device::CreateBuffer);
			case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
				return describe(&ID3D11Device::CreateTexture1D);
			case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
				return describe(&ID3D11Device::CreateTexture2D);
			case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
				return describe(&ID3D11Device::CreateTexture3D);
			default:
				return false;
			}
		}
	}
}

// clang-format off
#define TW_STRIP(...) __VA_ARGS__
#define TW_ZERO(p) ::RenderGraph::Engine::Tripwire::Detail::Zero(p);
#define TW_ZERO_N(p, n) ::RenderGraph::Engine::Tripwire::Detail::ZeroN(p, n);
#define TW_ZERO_N_AT(p, n) ::RenderGraph::Engine::Tripwire::Detail::ZeroAt(p, n);
#define TW_ZERO_BYTES(p, n) ::RenderGraph::Engine::Tripwire::Detail::ZeroBytes(p, n);
#define TW_UNWRAP(p) twUnwrap.Object(p)
#define TW_UNWRAP_N(p, n) twUnwrap.Array(p, n)

#define TW_SLOT_ENUM(Ret, Name, Params, Args, Fail) Name,
#define TW_SLOT_NAME(Ret, Name, Params, Args, Fail) #Name,
// A wrapped object may be a handle too. It hears who called, so a call it cannot answer is noted as that plugin's.
#define TW_TRIP(Ret, Name, Params, Args, Fail)                                                         \
	Ret STDMETHODCALLTYPE Name Params override                                                         \
	{                                                                                                  \
		void* const twCaller = _ReturnAddress();                                                       \
		if (core.Enter(#Name, twCaller)) {                                                             \
			const ::RenderGraph::Engine::Tripwire::ForeignDraws::OuterCaller twOuter(twCaller);        \
			return static_cast<Interface*>(core.Wrapped())->Name Args;                                 \
		}                                                                                              \
		TW_STRIP Fail return ::RenderGraph::Engine::Tripwire::Detail::Failure<Ret>();                  \
	}

// For the device and the swap chain, whose handle classes override every slot.
#define TW_NO_TRIP(Ret, Name, Params, Args, Fail)

// Another plugin's call goes to its thread's deferred context (ForeignDraws), its getters of bound state too. The engine's binds reach nothing:
// the graph's passes bind their own.
#define TW_TRIP_CONTEXT(Ret, Name, Params, Args, Fail)                                                                \
	Ret STDMETHODCALLTYPE Name Params override                                                                        \
	{                                                                                                                 \
		void* const twCaller = const_cast<void*>(                                                                     \
			::RenderGraph::Engine::Tripwire::Detail::ThroughPatches(_ReturnAddress()));                               \
		ID3D11DeviceContext* twForeign = nullptr;                                                                     \
		if constexpr (::RenderGraph::Engine::Tripwire::ForeignDraws::Forwards(#Name))                                 \
			twForeign = ::RenderGraph::Engine::Tripwire::ForeignDraws::For(twCaller,                                  \
				::RenderGraph::Engine::Tripwire::ForeignDraws::CallOf(#Name));                                        \
		else if constexpr (::RenderGraph::Engine::Tripwire::ForeignDraws::Reads(#Name))                               \
			twForeign = ::RenderGraph::Engine::Tripwire::ForeignDraws::Reader(twCaller,                               \
				::RenderGraph::Engine::Tripwire::ForeignDraws::ReadsTargets(#Name));                                  \
		if (twForeign) {                                                                                              \
			[[maybe_unused]] ::RenderGraph::Engine::Tripwire::ForeignDraws::Unwrapper twUnwrap(twCaller, #Name);      \
			return twForeign->Name Args;                                                                              \
		}                                                                                                             \
		if constexpr (!::RenderGraph::Engine::Tripwire::ForeignDraws::Binds(#Name))                                   \
			core.Trip(static_cast<std::uint16_t>(Slot::Name), #Name, twCaller);                                       \
		TW_STRIP Fail return ::RenderGraph::Engine::Tripwire::Detail::Failure<Ret>();                                 \
	}

// Each entry is an override, so a missed slot leaves the class abstract and the factories' static_asserts catch it.
#define TW_DECLARE_TRIPS(Iface) TW_DECLARE_TRIPS_AS(Iface, TW_TRIP)
#define TW_DECLARE_TRIPS_AS(Iface, TripMacro)                                                                         \
	class Iface##Trips : public Iface                                                                                 \
	{                                                                                                                 \
	public:                                                                                                           \
		using Interface = Iface;                                                                                      \
		enum class Slot : std::uint16_t { QueryInterface, AddRef, Release, TW_SLOTS_##Iface(TW_SLOT_ENUM) Count };   \
		static_assert(static_cast<std::uint16_t>(Slot::Count) == TW_SLOT_COUNT_##Iface);                             \
		static_assert(static_cast<std::size_t>(Slot::Count) <= ::RenderGraph::Engine::Tripwire::kMaxMethodSlots); \
		static constexpr const char* kSlotNames[] = { "QueryInterface", "AddRef", "Release",                          \
			TW_SLOTS_##Iface(TW_SLOT_NAME) };                                                                         \
		static inline const IID kIids[] = { TW_IIDS_##Iface };                                                        \
		TW_SLOTS_##Iface(TripMacro)                                                                                   \
	protected:                                                                                                        \
		Iface##Trips() = default;                                                                                     \
		::RenderGraph::Engine::Tripwire::HandleCore core;                                                             \
	};
// clang-format on

namespace RenderGraph::Engine::Tripwire
{
	TW_DECLARE_TRIPS(ID3D11Texture1D)
	TW_DECLARE_TRIPS(ID3D11Texture2D)
	TW_DECLARE_TRIPS(ID3D11Texture3D)
	TW_DECLARE_TRIPS(ID3D11Buffer)
	TW_DECLARE_TRIPS(ID3D11ShaderResourceView)
	TW_DECLARE_TRIPS(ID3D11RenderTargetView)
	TW_DECLARE_TRIPS(ID3D11DepthStencilView)
	TW_DECLARE_TRIPS(ID3D11UnorderedAccessView)
	TW_DECLARE_TRIPS(ID3D11VertexShader)
	TW_DECLARE_TRIPS(ID3D11PixelShader)
	TW_DECLARE_TRIPS(ID3D11ComputeShader)
	TW_DECLARE_TRIPS(ID3D11InputLayout)
	TW_DECLARE_TRIPS(ID3D11BlendState)
	TW_DECLARE_TRIPS(ID3D11DepthStencilState)
	TW_DECLARE_TRIPS(ID3D11RasterizerState)
	TW_DECLARE_TRIPS(ID3D11SamplerState)
	TW_DECLARE_TRIPS(ID3D11Query)
	// The context's trips name parameters they never read.
#pragma warning(push)
#pragma warning(disable: 4100)
	TW_DECLARE_TRIPS_AS(ID3D11DeviceContext, TW_TRIP_CONTEXT)
#pragma warning(pop)
	TW_DECLARE_TRIPS_AS(ID3D11Device, TW_NO_TRIP)
	TW_DECLARE_TRIPS_AS(IDXGISwapChain, TW_NO_TRIP)

	namespace Detail
	{
		bool IsDebugName(REFGUID a_guid);

		HRESULT QueryInterface(HandleCore& a_core, IUnknown* a_self, std::span<const IID> a_iids, REFIID a_riid, void** a_out, void* a_caller);
		HRESULT SetPrivateData(HandleCore& a_core, REFGUID a_guid, UINT a_size, const void* a_data);
		HRESULT SetPrivateDataInterface(HandleCore& a_core, REFGUID a_guid, const IUnknown* a_data);
		HRESULT GetPrivateData(HandleCore& a_core, REFGUID a_guid, UINT* a_size, void* a_data, void* a_caller);
	}

	/** @brief IUnknown and the private data for every handle class. */
	template <class Self, class Trips, Kind K>
	class Handle : public Trips
	{
	public:
		static constexpr Kind kKind = K;
		using typename Trips::Interface;
		using typename Trips::Slot;

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override
		{
			return Detail::QueryInterface(this->core, static_cast<Interface*>(this), Trips::kIids, a_riid, a_out, _ReturnAddress());
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return ++this->core.refs; }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG left = --this->core.refs;
			if (left == 0)
				delete static_cast<Self*>(this);
			return left;
		}
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a_guid, UINT a_size, const void* a_data) override
		{
			return Detail::SetPrivateData(this->core, a_guid, a_size, a_data);
		}
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a_guid, UINT* a_size, void* a_data) override
		{
			return Detail::GetPrivateData(this->core, a_guid, a_size, a_data, _ReturnAddress());
		}
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a_guid, const IUnknown* a_data) override
		{
			return Detail::SetPrivateDataInterface(this->core, a_guid, a_data);
		}

		static HandleCore* CoreOf(void* a_object) { return &static_cast<Self*>(static_cast<Interface*>(a_object))->core; }

		template <class... A>
		static winrt::com_ptr<Interface> Make(Options&& a_options, IUnknown* a_wrap, A&&... a_args)
		{
			static_assert(!std::is_abstract_v<Self>, "a vtable slot has no implementation");
			auto* self = new Self(std::forward<A>(a_args)...);
			self->core.Init(K, std::move(a_options), a_wrap);
			Interface* object = self;
			Detail::RegisterHandleClass(K, *reinterpret_cast<void* const*>(object), &CoreOf, static_cast<std::size_t>(Slot::Count));
			winrt::com_ptr<Interface> out;
			out.attach(object);
			return out;
		}

	protected:
		Handle() = default;
	};

	/** @brief A handle that a device makes. Plugins ask an engine object for its device and create their own objects there. */
	template <class Self, class Trips, Kind K>
	class ChildHandle : public Handle<Self, Trips, K>
	{
	public:
		void STDMETHODCALLTYPE GetDevice(ID3D11Device** a_out) override
		{
			Detail::Give(EngineDevice(), a_out);
		}

	protected:
		ChildHandle() = default;
	};

	/** @brief What GetDesc answers, which Retarget swaps. */
	template <class Desc>
	class SwappedDesc
	{
	public:
		explicit SwappedDesc(const Desc& a_desc) :
			descs{ a_desc, a_desc } {}

		Desc Get() const { return descs[current.load(std::memory_order_acquire)]; }
		/** @brief Render owner only. Two calls while one Get copies could tear it: they are a frame apart, and the copy takes a few instructions. */
		void Set(const Desc& a_desc)
		{
			const std::uint8_t next = current.load(std::memory_order_relaxed) ^ 1u;
			descs[next] = a_desc;
			current.store(next, std::memory_order_release);
		}

	private:
		std::array<Desc, 2> descs;
		std::atomic<std::uint8_t> current{ 0 };
	};

	template <class Trips, Kind K, class Desc, D3D11_RESOURCE_DIMENSION Dimension>
	class ResourceHandle final : public ChildHandle<ResourceHandle<Trips, K, Desc, Dimension>, Trips, K>
	{
	public:
		explicit ResourceHandle(const Desc& a_desc) :
			desc(a_desc) {}
		void STDMETHODCALLTYPE GetDesc(Desc* a_out) override
		{
			if (!a_out)
				return;
			*a_out = desc.Get();
			if constexpr (K == Kind::Texture2D)
				ForeignDraws::DescribeForPlugin(_ReturnAddress(), this, *a_out);
		}
		void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION* a_out) override
		{
			if (a_out)
				*a_out = Dimension;
		}

		SwappedDesc<Desc> desc;
	};

	template <class Trips, Kind K, class Desc>
	class ViewHandle final : public ChildHandle<ViewHandle<Trips, K, Desc>, Trips, K>
	{
	public:
		ViewHandle(ID3D11Resource* a_resource, const Desc& a_desc) :
			desc(a_desc)
		{
			resource.copy_from(a_resource);
		}
		void STDMETHODCALLTYPE GetDesc(Desc* a_out) override
		{
			if (a_out)
				*a_out = desc.Get();
		}
		void STDMETHODCALLTYPE GetResource(ID3D11Resource** a_out) override
		{
			if (resource) {
				if (a_out)
					resource.copy_to(a_out);
				return;
			}
			if (this->core.Enter("GetResource", _ReturnAddress())) {
				static_cast<typename Trips::Interface*>(this->core.Wrapped())->GetResource(a_out);
				return;
			}
			Detail::Zero(a_out);
		}

		SwappedDesc<Desc> desc;
		/** @brief What GetResource answers. Retarget leaves it: it is the field's stable texture handle. */
		winrt::com_ptr<ID3D11Resource> resource;
	};

	template <class Trips, Kind K, class Desc>
	class DescHandle final : public ChildHandle<DescHandle<Trips, K, Desc>, Trips, K>
	{
	public:
		explicit DescHandle(const Desc& a_desc) :
			desc(a_desc) {}
		void STDMETHODCALLTYPE GetDesc(Desc* a_out) override
		{
			if (a_out)
				*a_out = desc;
		}

		const Desc desc;
	};

	/** @brief A shader or an input layout: nothing but its identity. */
	template <class Trips, Kind K>
	class PlainHandle final : public ChildHandle<PlainHandle<Trips, K>, Trips, K>
	{
	};

	class DeviceHandle final : public Handle<DeviceHandle, ID3D11DeviceTrips, Kind::Device>
	{
	public:
		void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** a_out) override { Detail::Give(EngineContext(), a_out); }
		HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture2D** a_out) override;

		/** @name Answered through the native services. */
		/** @{ */
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Buffer** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture1D** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture3D** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
			ID3D11ShaderResourceView** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC* a_desc,
			ID3D11UnorderedAccessView** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC* a_desc,
			ID3D11RenderTargetView** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc,
			ID3D11DepthStencilView** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* a_elements, UINT a_count, const void* a_bytecode, SIZE_T a_length,
			ID3D11InputLayout** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateVertexShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11VertexShader** a_out) override;
		HRESULT STDMETHODCALLTYPE CreatePixelShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11PixelShader** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateComputeShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11ComputeShader** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC* a_desc, ID3D11BlendState** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* a_desc, ID3D11DepthStencilState** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC* a_desc, ID3D11RasterizerState** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC* a_desc, ID3D11SamplerState** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* a_desc, ID3D11Query** a_out) override;
		D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return D3D_FEATURE_LEVEL_11_1; }
		UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
		/** @brief A lost device shows in BasicRHI's device-loss report and the graph's stop. */
		HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return S_OK; }
		HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE a_feature, void* a_data, UINT a_size) override;
		HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT a_format, UINT* a_support) override;
		HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT a_format, UINT a_sampleCount, UINT* a_levels) override;
		HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT a_flags, ID3D11DeviceContext** a_out) override;
		/** @} */

		/** @name Another plugin's only, on its own device. */
		/** @{ */
		HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11GeometryShader** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void* a_bytecode, SIZE_T a_length, const D3D11_SO_DECLARATION_ENTRY* a_entries, UINT a_entryCount,
			const UINT* a_strides, UINT a_strideCount, UINT a_stream, ID3D11ClassLinkage* a_linkage, ID3D11GeometryShader** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateHullShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11HullShader** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateDomainShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11DomainShader** a_out) override;
		HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC* a_desc, ID3D11Predicate** a_out) override;
		HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC* a_desc, ID3D11Counter** a_out) override;
		HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE a_handle, REFIID a_riid, void** a_out) override;
		HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC* a_desc, D3D11_COUNTER_TYPE* a_type, UINT* a_active, LPSTR a_name, UINT* a_nameLength, LPSTR a_units,
			UINT* a_unitsLength, LPSTR a_description, UINT* a_descriptionLength) override;
		HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT a_flags) override;
		void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* a_info) override;
		UINT STDMETHODCALLTYPE GetExceptionMode() override;
		/** @} */
	};

	/** @brief It drops the engine's binds, draws and dispatches. A plugin's go to the side device. */
	class DeviceContextHandle final : public ChildHandle<DeviceContextHandle, ID3D11DeviceContextTrips, Kind::DeviceContext>
	{
	public:
		/** @name Answered through the native services. */
		/** @{ */
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override;
		HRESULT STDMETHODCALLTYPE Map(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out) override;
		void STDMETHODCALLTYPE Unmap(ID3D11Resource* a_resource, UINT a_subresource) override;
		void STDMETHODCALLTYPE UpdateSubresource(ID3D11Resource* a_resource, UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch,
			UINT a_depthPitch) override;
		void STDMETHODCALLTYPE CopyResource(ID3D11Resource* a_destination, ID3D11Resource* a_source) override;
		void STDMETHODCALLTYPE CopySubresourceRegion(ID3D11Resource* a_destination, UINT a_destinationSubresource, UINT a_x, UINT a_y, UINT a_z,
			ID3D11Resource* a_source, UINT a_sourceSubresource, const D3D11_BOX* a_box) override;
		void STDMETHODCALLTYPE GenerateMips(ID3D11ShaderResourceView* a_view) override;
		void STDMETHODCALLTYPE ResolveSubresource(ID3D11Resource* a_destination, UINT a_destinationSubresource, ID3D11Resource* a_source,
			UINT a_sourceSubresource, DXGI_FORMAT a_format) override;
		void STDMETHODCALLTYPE ClearRenderTargetView(ID3D11RenderTargetView* a_view, const FLOAT a_color[4]) override;
		void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView* a_view, const UINT a_values[4]) override;
		void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView* a_view, const FLOAT a_values[4]) override;
		void STDMETHODCALLTYPE ClearDepthStencilView(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil) override;
		void STDMETHODCALLTYPE Begin(ID3D11Asynchronous* a_query) override;
		void STDMETHODCALLTYPE End(ID3D11Asynchronous* a_query) override;
		HRESULT STDMETHODCALLTYPE GetData(ID3D11Asynchronous* a_query, void* a_data, UINT a_size, UINT a_flags) override;
		/** @} */
		/** @name Binds that take more than the generated forwarding. */
		/** @{ */
		void STDMETHODCALLTYPE CSSetUnorderedAccessViews(UINT a_start, UINT a_count, ID3D11UnorderedAccessView* const* a_views, const UINT* a_initialCounts) override;
		void STDMETHODCALLTYPE OMSetRenderTargets(UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth) override;
		void STDMETHODCALLTYPE OMSetBlendState(ID3D11BlendState* a_state, const FLOAT a_factor[4], UINT a_sampleMask) override;
		void STDMETHODCALLTYPE OMGetBlendState(ID3D11BlendState** a_state, FLOAT a_factor[4], UINT* a_sampleMask) override;
		void STDMETHODCALLTYPE ClearState() override;
		/** @} */
		/** @name Another plugin's only, on its thread's deferred context. */
		/** @{ */
		void STDMETHODCALLTYPE ExecuteCommandList(ID3D11CommandList* a_list, BOOL a_restore) override;
		void STDMETHODCALLTYPE OMSetRenderTargetsAndUnorderedAccessViews(UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth,
			UINT a_uavStart, UINT a_uavCount, ID3D11UnorderedAccessView* const* a_uavs, const UINT* a_initialCounts) override;
		void STDMETHODCALLTYPE SOSetTargets(UINT a_count, ID3D11Buffer* const* a_items, const UINT* a_offsets) override;
		/** @} */
		/** @brief Does nothing, since every native operation is submitted when made. */
		void STDMETHODCALLTYPE Flush() override;
		D3D11_DEVICE_CONTEXT_TYPE STDMETHODCALLTYPE GetType() override { return D3D11_DEVICE_CONTEXT_IMMEDIATE; }
		UINT STDMETHODCALLTYPE GetContextFlags() override { return 0; }
	};

	/** @brief Goes to ORG's swap chain. Fullscreen calls succeed without changing anything. */
	class SwapChainHandle final : public Handle<SwapChainHandle, IDXGISwapChainTrips, Kind::SwapChain>
	{
	public:
		HRESULT STDMETHODCALLTYPE GetDevice(REFIID a_riid, void** a_out) override;
		HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* a_out) override;
		HRESULT STDMETHODCALLTYPE Present(UINT a_syncInterval, UINT a_flags) override;
		HRESULT STDMETHODCALLTYPE GetBuffer(UINT a_buffer, REFIID a_riid, void** a_out) override;
		HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags) override;
		HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* a_fullscreen, IDXGIOutput** a_target) override;
		HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL a_fullscreen, IDXGIOutput* a_target) override;
		/** @brief The window keeps its size. The engine's next resize follows it via WM_WINDOWPOSCHANGED. */
		HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** a_out) override;
		HRESULT STDMETHODCALLTYPE GetParent(REFIID a_riid, void** a_out) override;
		HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* a_out) override;
		HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* a_out) override;
	};

	using Texture1DHandle = ResourceHandle<ID3D11Texture1DTrips, Kind::Texture1D, D3D11_TEXTURE1D_DESC, D3D11_RESOURCE_DIMENSION_TEXTURE1D>;
	using Texture2DHandle = ResourceHandle<ID3D11Texture2DTrips, Kind::Texture2D, D3D11_TEXTURE2D_DESC, D3D11_RESOURCE_DIMENSION_TEXTURE2D>;
	using Texture3DHandle = ResourceHandle<ID3D11Texture3DTrips, Kind::Texture3D, D3D11_TEXTURE3D_DESC, D3D11_RESOURCE_DIMENSION_TEXTURE3D>;
	using BufferHandle = ResourceHandle<ID3D11BufferTrips, Kind::Buffer, D3D11_BUFFER_DESC, D3D11_RESOURCE_DIMENSION_BUFFER>;
	using ShaderResourceViewHandle = ViewHandle<ID3D11ShaderResourceViewTrips, Kind::ShaderResourceView, D3D11_SHADER_RESOURCE_VIEW_DESC>;
	using RenderTargetViewHandle = ViewHandle<ID3D11RenderTargetViewTrips, Kind::RenderTargetView, D3D11_RENDER_TARGET_VIEW_DESC>;
	using DepthStencilViewHandle = ViewHandle<ID3D11DepthStencilViewTrips, Kind::DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC>;
	using UnorderedAccessViewHandle = ViewHandle<ID3D11UnorderedAccessViewTrips, Kind::UnorderedAccessView, D3D11_UNORDERED_ACCESS_VIEW_DESC>;
	using VertexShaderHandle = PlainHandle<ID3D11VertexShaderTrips, Kind::VertexShader>;
	using PixelShaderHandle = PlainHandle<ID3D11PixelShaderTrips, Kind::PixelShader>;
	using ComputeShaderHandle = PlainHandle<ID3D11ComputeShaderTrips, Kind::ComputeShader>;
	using InputLayoutHandle = PlainHandle<ID3D11InputLayoutTrips, Kind::InputLayout>;
	using BlendStateHandle = DescHandle<ID3D11BlendStateTrips, Kind::BlendState, D3D11_BLEND_DESC>;
	using DepthStencilStateHandle = DescHandle<ID3D11DepthStencilStateTrips, Kind::DepthStencilState, D3D11_DEPTH_STENCIL_DESC>;
	using RasterizerStateHandle = DescHandle<ID3D11RasterizerStateTrips, Kind::RasterizerState, D3D11_RASTERIZER_DESC>;
	using SamplerStateHandle = DescHandle<ID3D11SamplerStateTrips, Kind::SamplerState, D3D11_SAMPLER_DESC>;
	using QueryHandle = DescHandle<ID3D11QueryTrips, Kind::Query, D3D11_QUERY_DESC>;
}
