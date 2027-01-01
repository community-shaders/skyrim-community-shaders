#pragma once

#include <d3d11.h>
#include <dxgi.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <winrt/base.h>

namespace org
{
	class RangeItem;
	class Resource;
}

/**
 * @brief Tripwire handles are COM objects that stand in the engine's ID3D11* and IDXGISwapChain fields once ORG owns the resource.
 *
 * IUnknown, GetDesc and debug names work. A handle can wrap another object and forwards every call to it. The native services
 * (NativeServices) answer the device, the context and the swap chain, and the context keeps binds and drops draws. Every other method logs
 * its call site once and fails harmlessly. Never pass a handle to the side device (ForeignDraws), which casts it to its own class and
 * crashes. The last Release frees the handle on any thread, but its ORG resource waits for the GPU (RenderGraphRuntime::ReleaseAtFrameEnd).
 */
namespace RenderGraph::Engine::Tripwire
{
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

	/** @brief In vtable order, so a name's index is its slot. */
	std::span<const char* const> SlotNames(Kind a_kind);

	/** @brief More than the largest vtable, ID3D11DeviceContext's 115 slots. */
	inline constexpr std::size_t kMaxMethodSlots = 128;

	struct Options
	{
		/** @brief The debug name. SetPrivateData can change it later. */
		std::string name;
		/** @brief The ORG resource the handle stands for. All three wait for the GPU after the last Release or a Retarget. */
		std::shared_ptr<org::Resource> graph;
		/** @brief Anything else the handle keeps alive. */
		std::shared_ptr<const void> owner;
		/** @brief What GeometryOf answers, for a static vertex or index buffer. */
		std::shared_ptr<org::RangeItem> geometry;
	};

	/** @name Factories
	 * Each makes a handle with one reference. a_wrap is the object it forwards to, or null.
	 * @{ */
	winrt::com_ptr<ID3D11Texture1D> CreateTexture1D(const D3D11_TEXTURE1D_DESC& a_desc, Options a_options = {});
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
	/** @brief Shader and input layout handles keep neither bytecode nor elements: the native pipelines are built from CS's own. */
	winrt::com_ptr<ID3D11VertexShader> CreateVertexShader(Options a_options = {});
	winrt::com_ptr<ID3D11PixelShader> CreatePixelShader(Options a_options = {});
	winrt::com_ptr<ID3D11ComputeShader> CreateComputeShader(Options a_options = {});
	winrt::com_ptr<ID3D11InputLayout> CreateInputLayout(Options a_options = {});
	winrt::com_ptr<ID3D11BlendState> CreateBlendState(const D3D11_BLEND_DESC& a_desc, Options a_options = {});
	winrt::com_ptr<ID3D11DepthStencilState> CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC& a_desc, Options a_options = {});
	winrt::com_ptr<ID3D11RasterizerState> CreateRasterizerState(const D3D11_RASTERIZER_DESC& a_desc, Options a_options = {});
	winrt::com_ptr<ID3D11SamplerState> CreateSamplerState(const D3D11_SAMPLER_DESC& a_desc, Options a_options = {});
	winrt::com_ptr<ID3D11Query> CreateQuery(const D3D11_QUERY_DESC& a_desc, Options a_options = {});
	winrt::com_ptr<ID3D11DeviceContext> CreateDeviceContext(Options a_options = {});
	winrt::com_ptr<ID3D11Device> CreateDevice(Options a_options = {});
	winrt::com_ptr<IDXGISwapChain> CreateSwapChain(Options a_options = {});
	/** @} */

	/** @brief What a handle stands for after Retarget. */
	template <class Desc>
	struct Target
	{
		IUnknown* wrap = nullptr;  // the native handle; null = unbacked
		Desc desc{};
		std::shared_ptr<org::Resource> graph;  // what GraphResourceOf answers
		std::shared_ptr<const void> owner;     // kept alive with it
	};

	/**
	 * @brief Points a_handle at another object, which gets one reference. What it stood for waits for the GPU. Fatal for a handle that
	 * is not a resource or view handle, for a kind mismatch, and outside the frame's adoption point.
	 * The engine's shadow state still holds the same pointer, so the caller marks its bindings dirty afterwards.
	 */
	void Retarget(ID3D11Texture2D* a_handle, Target<D3D11_TEXTURE2D_DESC> a_target);
	void Retarget(ID3D11Texture3D* a_handle, Target<D3D11_TEXTURE3D_DESC> a_target);
	void Retarget(ID3D11ShaderResourceView* a_handle, Target<D3D11_SHADER_RESOURCE_VIEW_DESC> a_target);
	void Retarget(ID3D11RenderTargetView* a_handle, Target<D3D11_RENDER_TARGET_VIEW_DESC> a_target);
	void Retarget(ID3D11DepthStencilView* a_handle, Target<D3D11_DEPTH_STENCIL_VIEW_DESC> a_target);
	void Retarget(ID3D11UnorderedAccessView* a_handle, Target<D3D11_UNORDERED_ACCESS_VIEW_DESC> a_target);

	/**
	 * @name Unbacked handles. Nothing is behind them until Retarget: every call but GetDesc fails harmlessly. A view made with a null a_wrap over
	 * one is unbacked too.
	 * @{ */
	winrt::com_ptr<ID3D11Texture2D> CreateUnbackedTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, Options a_options);
	winrt::com_ptr<ID3D11Texture3D> CreateUnbackedTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, Options a_options);
	/** @} */

	/** @brief Whether the handle has nothing behind it. Any thread. */
	bool IsUnbacked(const void* a_object);

	/** @brief The handles the engine has for the whole process. */
	struct EngineObjects
	{
		ID3D11Device* device = nullptr;
		ID3D11DeviceContext* context = nullptr;
		IDXGISwapChain* swapChain = nullptr;
	};

	/**
	 * @brief Keeps the engine's handles for the process and recognises them by their addresses from then on. Overlays hook these by pointing them at
	 * a changed copy of their vtable, which IsHandle would otherwise take for a foreign object. Once, before the engine or another plugin can
	 * reach them.
	 */
	void InstallEngineObjects(const EngineObjects& a_objects);

	/** @brief All null before InstallEngineObjects. Any thread. */
	EngineObjects EngineHandles();

	inline ID3D11Device* EngineDevice() { return EngineHandles().device; }
	inline ID3D11DeviceContext* EngineContext() { return EngineHandles().context; }

	struct Info
	{
		Kind kind = Kind::Count;
		std::string name;
		std::shared_ptr<org::Resource> graph;
	};

	/** @brief Safe on any COM object. */
	bool IsHandle(const void* a_object);

	/** @brief kind is Count when a_object is not a handle. */
	Info Describe(const void* a_object);

	/**
	 * @brief A handle's wrapped D3D11 object or null, without a reference. Retarget may swap it, and the old one is freed once the GPU finished the
	 * work submitted by then, so only compare it or use it at once.
	 */
	IUnknown* WrappedOf(const void* a_object);

	/** @brief A handle's kind, cheaper than Describe. Count when a_object is not a handle. */
	Kind KindOf(const void* a_object);

	/** @brief The ORG resource behind an engine field, whether it holds a handle or a plain object with AttachGraphResource. Any thread. */
	std::shared_ptr<org::Resource> GraphResourceOf(const void* a_object);

	/** @brief The geometry pool's object behind a static vertex or index buffer. Any thread. */
	std::shared_ptr<org::RangeItem> GeometryOf(const void* a_object);

	/**
	 * @brief Ties an ORG resource or geometry object to a plain D3D11 object through private data, so GraphResourceOf and GeometryOf find it.
	 * Call once at creation, before the object is shared.
	 */
	bool AttachGraphResource(void* a_object, std::shared_ptr<org::Resource> a_graph, std::shared_ptr<const void> a_owner = {},
		std::shared_ptr<org::RangeItem> a_geometry = {});

	/** @brief What a handle wraps, through any handles it wraps in turn, without a reference: for a native handle the innermost handle, else a_object. */
	IUnknown* UnwrapObject(IUnknown* a_object);

	/** @brief As UnwrapObject, but null for a native handle. */
	IUnknown* WrappedObject(IUnknown* a_object);

	template <class T>
		requires std::is_base_of_v<IUnknown, T>
	T* Unwrap(T* a_object)
	{
		if (!a_object || !IsHandle(a_object))
			return a_object;
		return static_cast<T*>(UnwrapObject(const_cast<IUnknown*>(static_cast<const IUnknown*>(a_object))));
	}

	/** @brief For an engine field, which CommonLib types as its own REX::W32 twin of the interface. */
	template <class T>
		requires(!std::is_base_of_v<IUnknown, T>)
	auto* Unwrap(T* a_object)
	{
		auto* real = REX::W32::AsReal(const_cast<std::remove_const_t<T>*>(a_object));
		using Real = std::remove_pointer_t<decltype(real)>;
		return Unwrap(static_cast<std::conditional_t<std::is_const_v<T>, const Real, Real>*>(real));
	}

	/** @brief For logs: whose vtable the object has and which slots other plugins patched. Safe on a pointer that is not an object. Slow. */
	std::string DescribeObject(const void* a_object, Kind a_expected);

	/** @brief The DLL that made or patched an object that is not CS's handle, or empty when it cannot be told. */
	std::string ReplacingModule(const void* a_object);

	std::shared_ptr<const void> OwnerOf(const void* a_object);

	/** @brief What native device, context and swap chain handles answer. Every entry is set. */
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
		/** @brief The swap chain's parent: the factory of the adapter the game renders on. */
		HRESULT (*getFactory)(REFIID a_riid, void** a_out) = nullptr;
		/** @brief How many presents the game has asked for, those that still wait for their frame included. */
		UINT (*lastPresentCount)() = nullptr;
		/** @} */
		/** @name The device's queries. */
		/** @{ */
		HRESULT (*checkFeatureSupport)(D3D11_FEATURE a_feature, void* a_data, UINT a_size) = nullptr;
		HRESULT (*checkFormatSupport)(DXGI_FORMAT a_format, UINT* a_support) = nullptr;
		/** @} */
		/** @name The immediate context's work outside draws, run on the graphics queue in call order between the graph's epochs. */
		/** @{ */
		HRESULT (*map)(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE* a_out) = nullptr;
		void (*unmap)(ID3D11Resource* a_resource, UINT a_subresource) = nullptr;
		void (*updateSubresource)(ID3D11Resource* a_resource, UINT a_subresource, const D3D11_BOX* a_box, const void* a_data, UINT a_rowPitch,
			UINT a_depthPitch) = nullptr;
		void (*copyResource)(ID3D11Resource* a_destination, ID3D11Resource* a_source) = nullptr;
		void (*clearRenderTargetView)(ID3D11RenderTargetView* a_view, const FLOAT a_color[4]) = nullptr;
		void (*clearDepthStencilView)(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil) = nullptr;
		/** @brief End marks the context's work so far, and GetData answers once it is done. */
		void (*end)(ID3D11Asynchronous* a_query) = nullptr;
		HRESULT (*getData)(ID3D11Asynchronous* a_query, void* a_data, UINT a_size, UINT a_flags) = nullptr;
		HRESULT (*queryContext)(REFIID a_riid, void** a_out) = nullptr;
		/** @} */
	};

	/** @brief Installs the native services once, before the device, context and swap chain handles are made. */
	void SetNativeServices(const NativeServices& a_services);
}
