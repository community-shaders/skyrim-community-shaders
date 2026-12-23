#pragma once

#include <d3d11.h>
#include <dxgi.h>

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <winrt/base.h>

namespace org
{
	class RangeItem;
	class Resource;
}

/**
 * @brief Tripwire handles are COM objects that stand in the engine's ID3D11* and IDXGISwapChain fields once ORG owns the resource.
 *
 * IUnknown, GetDesc and debug names work. Every other method is a tripwire that logs its call site once and fails harmlessly.
 * A guest handle wraps a D3D11 object and forwards every call to it, logging only watched methods. The context is the exception:
 * in both modes it keeps binds and drops draws, and a guest one forwards only the work outside draws (see DeviceContextHandle).
 * Never pass a handle straight to DXVK's own device or context, since DXVK casts it to its own class and crashes. Use Unwrap.
 * The last Release frees the handle on any thread, but its ORG resource is queued for ServiceRetired so GPU memory outlives use.
 * CS_ORG_TRIPWIRE_LOG=1 logs call site reports, and CS_ORG_TRIPWIRE_SELFTEST=1 runs a self-test at startup.
 */
namespace RenderGraph::Engine::Tripwire
{
	/** @brief The interface a handle implements. */
	enum class Kind : std::uint8_t
	{
		Texture1D,
		Texture2D,
		Texture3D,
		Buffer,
		ShaderResourceView,
		RenderTargetView,
		DepthStencilView,
		UnorderedAccessView,
		VertexShader,
		PixelShader,
		ComputeShader,
		InputLayout,
		BlendState,
		DepthStencilState,
		RasterizerState,
		SamplerState,
		Query,
		DeviceContext,
		Device,
		SwapChain,
		Count
	};

	const char* InterfaceName(Kind a_kind);

	/** @brief The interface's method names in vtable order, so a name's index is its vtable slot. */
	std::span<const char* const> SlotNames(Kind a_kind);

	/** @brief More than the largest vtable, ID3D11DeviceContext's 115 slots. */
	inline constexpr std::size_t kMaxMethodSlots = 128;

	struct Options
	{
		/** @brief The debug name shown in the log. SetPrivateData can change it later. */
		std::string name;
		/** @brief The ORG resource the handle stands for. Released through ServiceRetired after the last Release or a Retarget. */
		std::shared_ptr<org::Resource> graph;
		/** @brief Anything else the handle keeps alive, released with the graph resource. */
		std::shared_ptr<const void> owner;
		/** @brief What GeometryOf answers, for a static vertex or index buffer. Released with the graph resource. */
		std::shared_ptr<org::RangeItem> geometry;
	};

	/** @name Factories
	 * Each makes a handle with one reference. a_wrap is the D3D11 object for guest mode, or null for native mode. They never fail.
	 * @{ */
	winrt::com_ptr<ID3D11Texture1D> CreateTexture1D(const D3D11_TEXTURE1D_DESC& a_desc, Options a_options = {}, ID3D11Texture1D* a_wrap = nullptr);
	winrt::com_ptr<ID3D11Texture2D> CreateTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, Options a_options = {}, ID3D11Texture2D* a_wrap = nullptr);
	winrt::com_ptr<ID3D11Texture3D> CreateTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, Options a_options = {}, ID3D11Texture3D* a_wrap = nullptr);
	winrt::com_ptr<ID3D11Buffer> CreateBuffer(const D3D11_BUFFER_DESC& a_desc, Options a_options = {}, ID3D11Buffer* a_wrap = nullptr);
	winrt::com_ptr<ID3D11ShaderResourceView> CreateShaderResourceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc,
		Options a_options = {}, ID3D11ShaderResourceView* a_wrap = nullptr);
	winrt::com_ptr<ID3D11RenderTargetView> CreateRenderTargetView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC& a_desc,
		Options a_options = {}, ID3D11RenderTargetView* a_wrap = nullptr);
	winrt::com_ptr<ID3D11DepthStencilView> CreateDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC& a_desc,
		Options a_options = {}, ID3D11DepthStencilView* a_wrap = nullptr);
	winrt::com_ptr<ID3D11UnorderedAccessView> CreateUnorderedAccessView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc,
		Options a_options = {}, ID3D11UnorderedAccessView* a_wrap = nullptr);
	/** @brief Shader handles keep no bytecode: in graph mode nothing reads it, since the native pipelines are built from the HLSL sources. */
	winrt::com_ptr<ID3D11VertexShader> CreateVertexShader(Options a_options = {}, ID3D11VertexShader* a_wrap = nullptr);
	winrt::com_ptr<ID3D11PixelShader> CreatePixelShader(Options a_options = {}, ID3D11PixelShader* a_wrap = nullptr);
	winrt::com_ptr<ID3D11ComputeShader> CreateComputeShader(Options a_options = {}, ID3D11ComputeShader* a_wrap = nullptr);
	/** @brief Keeps a copy of the elements. */
	winrt::com_ptr<ID3D11InputLayout> CreateInputLayout(std::span<const D3D11_INPUT_ELEMENT_DESC> a_elements, Options a_options = {}, ID3D11InputLayout* a_wrap = nullptr);
	winrt::com_ptr<ID3D11BlendState> CreateBlendState(const D3D11_BLEND_DESC& a_desc, Options a_options = {}, ID3D11BlendState* a_wrap = nullptr);
	winrt::com_ptr<ID3D11DepthStencilState> CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC& a_desc, Options a_options = {}, ID3D11DepthStencilState* a_wrap = nullptr);
	winrt::com_ptr<ID3D11RasterizerState> CreateRasterizerState(const D3D11_RASTERIZER_DESC& a_desc, Options a_options = {}, ID3D11RasterizerState* a_wrap = nullptr);
	winrt::com_ptr<ID3D11SamplerState> CreateSamplerState(const D3D11_SAMPLER_DESC& a_desc, Options a_options = {}, ID3D11SamplerState* a_wrap = nullptr);
	winrt::com_ptr<ID3D11Query> CreateQuery(const D3D11_QUERY_DESC& a_desc, Options a_options = {}, ID3D11Query* a_wrap = nullptr);
	/** @brief The immediate context, the device and the swap chain. Everything but IUnknown is a tripwire. */
	winrt::com_ptr<ID3D11DeviceContext> CreateDeviceContext(Options a_options = {}, ID3D11DeviceContext* a_wrap = nullptr);
	winrt::com_ptr<ID3D11Device> CreateDevice(Options a_options = {}, ID3D11Device* a_wrap = nullptr);
	winrt::com_ptr<IDXGISwapChain> CreateSwapChain(const DXGI_SWAP_CHAIN_DESC& a_desc, Options a_options = {}, IDXGISwapChain* a_wrap = nullptr);
	/** @} */

	/** @brief What a handle stands for after Retarget. a_wrap gets one reference. */
	template <class Desc>
	struct Target
	{
		IUnknown* wrap = nullptr;               // DXVK's object (guest) or the native handle (native); null = unbacked
		Desc desc{};                            // what GetDesc answers from now on
		std::shared_ptr<org::Resource> graph;   // what GraphResourceOf answers
		std::shared_ptr<const void> owner;      // kept alive with it
	};

	/**
	 * @brief Points a_handle at another object. Calls made after it forward to a_target.wrap. The old object, graph resource and
	 * owner go to the retire queue (ServiceRetired), so DXVK and the GPU can finish with them. Fatal for a handle that is not a
	 * resource or view handle, for a kind mismatch, and off the render owner. Only at the frame's adoption point.
	 * The engine's shadow state still holds the same pointer, so the caller marks its bindings dirty afterwards.
	 */
	void Retarget(ID3D11Texture2D* a_handle, Target<D3D11_TEXTURE2D_DESC> a_target);
	void Retarget(ID3D11Texture3D* a_handle, Target<D3D11_TEXTURE3D_DESC> a_target);
	void Retarget(ID3D11ShaderResourceView* a_handle, Target<D3D11_SHADER_RESOURCE_VIEW_DESC> a_target);
	void Retarget(ID3D11RenderTargetView* a_handle, Target<D3D11_RENDER_TARGET_VIEW_DESC> a_target);
	void Retarget(ID3D11DepthStencilView* a_handle, Target<D3D11_DEPTH_STENCIL_VIEW_DESC> a_target);
	void Retarget(ID3D11UnorderedAccessView* a_handle, Target<D3D11_UNORDERED_ACCESS_VIEW_DESC> a_target);

	/**
	 * @name Unbacked handles. Nothing is behind them yet: every call trips and fails harmlessly, GetDesc answers a_desc.
	 * A view made with a null a_wrap over an unbacked resource is unbacked too. Retarget gives one an object.
	 * @{ */
	winrt::com_ptr<ID3D11Texture2D> CreateUnbackedTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, Options a_options);
	winrt::com_ptr<ID3D11Texture3D> CreateUnbackedTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, Options a_options);
	/** @} */

	/** @brief Whether the handle has nothing behind it, in either mode. The context drops work that passes one. Any thread. */
	bool IsUnbacked(const void* a_object);

	/**
	 * @brief After retargeting engine field handles: the engine's shadow state caches bound objects by pointer and skips a bind
	 * whose pointer did not change, so every render target, viewport, shader resource and UAV bind is marked dirty. The engine's
	 * next flush binds the new objects. Not ClearState, which would drop CS's own bindings too. Render owner, at the adoption point.
	 */
	void MarkEngineBindingsDirty();

	/** @brief Pairs a device handle with a context handle so each answers the other. Call once, before either is handed out. */
	bool PairDeviceAndContext(ID3D11Device* a_device, ID3D11DeviceContext* a_context);

	struct Info
	{
		Kind kind = Kind::Count;
		std::string name;
		std::shared_ptr<org::Resource> graph;
		/** @brief The wrapped D3D11 object without a reference added. Null in native mode. */
		IUnknown* wrapped = nullptr;
	};

	/** @brief Whether a_object is a tripwire handle. Safe on any COM object. */
	bool IsHandle(const void* a_object);

	/**
	 * @brief Keeps the engine's device, context or swap chain handle alive until the process ends, and recognises it by its address
	 * from then on. Overlays hook these objects by pointing them at a changed copy of their vtable, which IsHandle would otherwise
	 * take for a foreign object. Call before the engine or another plugin can reach the handle.
	 */
	void KeepEngineObject(IUnknown* a_handle);

	/** @brief a_object's handle data. kind is Count when it is not a handle. */
	Info Describe(const void* a_object);

	/** @brief A handle's wrapped D3D11 object, cheaper than Describe. Null when there is none. */
	IUnknown* WrappedOf(const void* a_object);

	/** @brief A handle's kind, cheaper than Describe. Count when a_object is not a handle. */
	Kind KindOf(const void* a_object);

	/** @brief The ORG resource behind an engine field, whether it holds a handle or a plain object with AttachGraphResource. Any thread. */
	std::shared_ptr<org::Resource> GraphResourceOf(const void* a_object);

	/** @brief The object in the geometry pool behind a static vertex or index buffer, found as GraphResourceOf finds its resource. Any thread. */
	std::shared_ptr<org::RangeItem> GeometryOf(const void* a_object);

	/**
	 * @brief Ties an ORG resource or a geometry object to a plain DXVK object through private data, so GraphResourceOf and GeometryOf
	 * find it. Released through ServiceRetired when the object dies. Call once at creation, before the object is shared.
	 */
	bool AttachGraphResource(void* a_object, std::shared_ptr<org::Resource> a_graph, std::shared_ptr<const void> a_owner = {},
		std::shared_ptr<org::RangeItem> a_geometry = {});

	/** @brief An input layout handle's elements, with semantic names owned by the handle. */
	std::span<const D3D11_INPUT_ELEMENT_DESC> InputElements(const void* a_object);

	/**
	 * @brief The object a handle wraps without a reference, through any handles it wraps in turn. a_object itself when not a handle; for
	 * a native handle, the innermost handle in native mode and null otherwise.
	 */
	IUnknown* UnwrapObject(IUnknown* a_object);

	/**
	 * @brief The D3D11 object a handle wraps without a reference, through any handles it wraps in turn: null for a native handle.
	 * a_object itself when not a handle.
	 */
	IUnknown* WrappedObject(IUnknown* a_object);

	template <class T>
		requires std::is_base_of_v<IUnknown, T>
	T* Unwrap(T* a_object)
	{
		if (!a_object || !IsHandle(a_object))
			return a_object;
		return static_cast<T*>(UnwrapObject(const_cast<IUnknown*>(static_cast<const IUnknown*>(a_object))));
	}

	/** @brief The same for an engine field, which CommonLib types as its own REX::W32 twin of the D3D11 interface. */
	template <class T>
		requires(!std::is_base_of_v<IUnknown, T>)
	auto* Unwrap(T* a_object)
	{
		auto* real = REX::W32::AsReal(const_cast<std::remove_const_t<T>*>(a_object));
		using Real = std::remove_pointer_t<decltype(real)>;
		return Unwrap(static_cast<std::conditional_t<std::is_const_v<T>, const Real, Real>*>(real));
	}

	/** @brief Makes a texture in place of a device handle's CreateTexture2D. False lets the call go on to the wrapped device. */
	using CreateTexture2DHook = bool (*)(const D3D11_TEXTURE2D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture2D** a_out);

	/**
	 * @brief While alive, a device handle's CreateTexture2D on this thread asks a_hook first. No vtable is patched.
	 * Scopes nest, and the hook runs with none set so the textures it makes are plain.
	 */
	class ScopedCreateTexture2DHook
	{
	public:
		explicit ScopedCreateTexture2DHook(CreateTexture2DHook a_hook);
		~ScopedCreateTexture2DHook();
		ScopedCreateTexture2DHook(const ScopedCreateTexture2DHook&) = delete;
		ScopedCreateTexture2DHook& operator=(const ScopedCreateTexture2DHook&) = delete;

	private:
		CreateTexture2DHook previous;
	};

	/** @brief Hands resources of released handles to the runtime, which keeps them until the GPU is past the D3D11 work. Render thread. */
	void ServiceRetired();

	/** @brief Takes the released handles' resources instead of ServiceRetired. */
	std::vector<std::shared_ptr<const void>> TakeRetired();

	/** @brief Runs the self-test and starts the periodic report when their switches are on. Installs nothing in the engine. */
	void Start();

	/** @brief The handles' self-test, in tests/Tripwire/TripwireSelfTest.cpp. Start runs it with CS_ORG_TRIPWIRE_SELFTEST=1. */
	namespace SelfTest
	{
		bool Requested();
		void Run();
	}

	/** @brief Logs what other plugins' calls did not get (PluginGaps.h), and every call site with its count when CS_ORG_TRIPWIRE_LOG=1. */
	void Report(std::string_view a_reason);

	/** @brief Stops the periodic report's thread and logs the exit report. */
	void Stop();

	/** @brief Names a code address for logs, with the Address Library ID and offset for game code. */
	std::string DescribeCaller(const void* a_address);

	/** @brief The module and offset a code address leads to, past jump stubs: a hook library's trampoline names the hook's own DLL. */
	std::string DescribeCode(const void* a_address);

	/**
	 * @brief Describes a device, context or swap chain for logs: CS's handle and the slots other plugins patched, or whose vtable
	 * the object has and where its methods lead. Safe on a pointer that is not an object. Slow, for startup and errors.
	 */
	std::string DescribeObject(const void* a_object, Kind a_expected);

	/** @brief The file name of the DLL that made or patched an object that is not CS's handle, or empty when it cannot be told. */
	std::string ReplacingModule(const void* a_object);

	/** @brief The file name of the module a_address lies in, for logs. */
	std::string ModuleNameAt(const void* a_address);

	/** @brief Whether a_address lies in CS's own image. */
	bool IsOwnCode(const void* a_address);

	bool IsGameCode(const void* a_address);

	/** @brief The Address Library ID of the game function holding a_address and the offset in it. Any thread. */
	bool GameFunction(const void* a_address, std::uint64_t& a_id, std::uint64_t& a_within);

	/** @brief The owner a handle keeps, or null. Any thread. */
	std::shared_ptr<const void> OwnerOf(const void* a_object);

	/**
	 * @brief What native device and swap chain handles answer instead of failing, since there is no DXVK to forward to.
	 * A null entry leaves its method a tripwire. Guest handles never use these.
	 */
	struct NativeServices
	{
		/** @name Resources. Each returns S_OK with one reference in the last argument, or a failure with it null. */
		/** @{ */
		HRESULT (*createTexture1D)(const D3D11_TEXTURE1D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture1D** a_out) = nullptr;
		HRESULT (*createTexture2D)(const D3D11_TEXTURE2D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture2D** a_out) = nullptr;
		HRESULT (*createTexture3D)(const D3D11_TEXTURE3D_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture3D** a_out) = nullptr;
		HRESULT (*createBuffer)(const D3D11_BUFFER_DESC& a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Buffer** a_out) = nullptr;
		/** @brief Told of a native texture handle's debug name, with the owner the handle keeps. */
		void (*nameResource)(const void* a_owner, const std::string& a_name) = nullptr;
		/** @} */
		/** @brief The device's QueryInterface for IDXGIDevice1, which the engine sets frame latency through. */
		HRESULT (*queryDxgiDevice)(REFIID a_riid, void** a_out) = nullptr;
		/** @name The swap chain. */
		/** @{ */
		HRESULT (*present)(UINT a_syncInterval, UINT a_flags) = nullptr;
		HRESULT (*getBuffer)(UINT a_buffer, REFIID a_riid, void** a_out) = nullptr;
		HRESULT (*resizeBuffers)(UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags) = nullptr;
		HRESULT (*getDesc)(DXGI_SWAP_CHAIN_DESC* a_out) = nullptr;
		HRESULT (*getContainingOutput)(IDXGIOutput** a_out) = nullptr;
		/** @} */
		/** @name The device's queries. */
		/** @{ */
		HRESULT (*checkFeatureSupport)(D3D11_FEATURE a_feature, void* a_data, UINT a_size) = nullptr;
		HRESULT (*checkFormatSupport)(DXGI_FORMAT a_format, UINT* a_support) = nullptr;
		/** @} */
		/**
		 * @name The immediate context's work outside draws. Each runs as its own command work on the graphics queue, in call order,
		 * between the graph's epochs.
		 */
		/** @{ */
		HRESULT (*map)(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out) = nullptr;
		void (*unmap)(ID3D11Resource* a_resource, UINT a_subresource) = nullptr;
		void (*updateSubresource)(ID3D11Resource* a_resource, UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch,
			UINT a_depthPitch) = nullptr;
		void (*copyResource)(ID3D11Resource* a_destination, ID3D11Resource* a_source) = nullptr;
		void (*copySubresourceRegion)(ID3D11Resource* a_destination, UINT a_destinationSubresource, UINT a_x, UINT a_y, UINT a_z, ID3D11Resource* a_source,
			UINT a_sourceSubresource, const D3D11_BOX* a_box) = nullptr;
		void (*generateMips)(ID3D11ShaderResourceView* a_view) = nullptr;
		void (*clearRenderTargetView)(ID3D11RenderTargetView* a_view, const FLOAT a_color[4]) = nullptr;
		void (*clearUnorderedAccessViewUint)(ID3D11UnorderedAccessView* a_view, const UINT a_values[4]) = nullptr;
		void (*clearUnorderedAccessViewFloat)(ID3D11UnorderedAccessView* a_view, const FLOAT a_values[4]) = nullptr;
		void (*clearDepthStencilView)(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil) = nullptr;
		/** @brief End marks the context's work so far, and GetData answers once it is done. */
		void (*end)(ID3D11Asynchronous* a_query) = nullptr;
		HRESULT (*getData)(ID3D11Asynchronous* a_query, void* a_data, UINT a_size, UINT a_flags) = nullptr;
		HRESULT (*queryContext)(REFIID a_riid, void** a_out) = nullptr;
		/** @} */
	};

	/** @brief Installs the native services once, before the native handles reach the engine. */
	void SetNativeServices(const NativeServices& a_services);

	/**
	 * @brief Told of every context call that reaches nothing, draws and dispatches among them, in either mode, before it is recorded.
	 * Must be cheap and must not call the context. Any thread.
	 */
	using ContextObserver = void (*)(std::uint16_t a_slot, void* a_caller);

	/** @brief Installs the context's single observer, the engine draw census (Flush.h). Null removes it. */
	void SetContextObserver(ContextObserver a_observer);

	/**
	 * @brief Lets the engine constants answer a Map or Unmap of the engine's pool constant buffers from CS memory, so it reaches
	 * neither DXVK nor the native context. Asked first in both graph modes. In guest mode a_resource is unwrapped, in native mode
	 * it is the handle the engine passed. Must not call the context. Any thread that drives the immediate context.
	 */
	struct MapHooks
	{
		bool (*map)(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out) = nullptr;
		bool (*unmap)(ID3D11Resource* a_resource, UINT a_subresource) = nullptr;
	};

	void SetMapHooks(const MapHooks& a_hooks);

	/** @brief Lets the skeleton's kMAIN copy run on the graph instead of DXVK. Must not call the guest context. Any thread. */
	using GuestCopyHook = bool (*)(ID3D11Resource* a_destination, ID3D11Resource* a_source);

	void SetGuestCopyHook(GuestCopyHook a_hook);
}
