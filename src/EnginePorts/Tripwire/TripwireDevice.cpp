// The tripwire's device and swap chain handles: the methods CS and the engine call on them.

#include "EnginePorts/Tripwire/GuestDevice.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "EnginePorts/Tripwire/TripwireInternal.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "Snapshot/EngineReads.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include "Globals.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Pipeline/StateConversion.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"
#include "Utils/D3D.h"

#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace RenderGraph::Engine::Tripwire
{
	DeviceHandle::~DeviceHandle()
	{
		ID3D11Device* self = this;
		Detail::pairedDevice.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
		// The context may outlive this device, so it must stop answering GetDevice with it.
		if (immediate)
			static_cast<DeviceContextHandle*>(immediate.get())->device.store(nullptr, std::memory_order_release);
	}

	void STDMETHODCALLTYPE DeviceHandle::GetImmediateContext(ID3D11DeviceContext** a_out)
	{
		if (immediate) {
			if (a_out)
				immediate.copy_to(a_out);
			return;
		}
		if (core.Enter(static_cast<std::uint16_t>(Slot::GetImmediateContext), "GetImmediateContext", _ReturnAddress())) {
			static_cast<ID3D11Device*>(core.Wrapped())->GetImmediateContext(a_out);
			return;
		}
		Detail::Zero(a_out);
	}

	namespace
	{
		thread_local CreateTexture2DHook t_createTexture2D = nullptr;
	}

	ScopedCreateTexture2DHook::ScopedCreateTexture2DHook(CreateTexture2DHook a_hook) :
		previous(std::exchange(t_createTexture2D, a_hook))
	{}

	ScopedCreateTexture2DHook::~ScopedCreateTexture2DHook()
	{
		t_createTexture2D = previous;
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateTexture2D(const D3D11_TEXTURE2D_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture2D** a_out)
	{
		// Native mode: another plugin's texture is made on its own device (ForeignDraws' side device).
		const void* const caller = Detail::ThroughPatches(_ReturnAddress());
		if (NativeOf(core))
			if (auto* const side = ForeignDraws::NativeDevice(caller))
				return ForeignDraws::Adopted(side->CreateTexture2D(a_desc, a_data, a_out), a_out);
		if (const auto hook = t_createTexture2D; hook && a_desc && a_out) {
			// The hook runs with no scope set, so a texture it makes through a device handle is plain.
			const ScopedCreateTexture2DHook none(nullptr);
			if (hook(*a_desc, a_data, a_out))
				return S_OK;
		}
		if (const auto* native = NativeOf(core); native && native->createTexture2D && a_desc && a_out)
			return native->createTexture2D(*a_desc, a_data, a_out);
		if (core.Enter(static_cast<std::uint16_t>(Slot::CreateTexture2D), "CreateTexture2D", const_cast<void*>(caller)))
			return static_cast<ID3D11Device*>(core.Wrapped())->CreateTexture2D(a_desc, a_data, a_out);
		Detail::Zero(a_out);
		return Detail::Failure<HRESULT>();
	}

	namespace
	{
		/** @brief What a null view description defaults from. */
		struct ViewSource
		{
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			UINT mips = 1, arraySize = 1, depth = 1, samples = 1;
			bool cube = false;
		};

		bool ViewSourceOf(ID3D11Resource* a_resource, ViewSource& a_out)
		{
			a_resource->GetType(&a_out.dimension);
			switch (a_out.dimension) {
			case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
				{
					D3D11_TEXTURE1D_DESC desc{};
					static_cast<ID3D11Texture1D*>(a_resource)->GetDesc(&desc);
					a_out.format = desc.Format;
					a_out.mips = desc.MipLevels ? desc.MipLevels : UINT(-1);  // 0 made the whole chain, -1 views all of it
					a_out.arraySize = desc.ArraySize;
					return true;
				}
			case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
				{
					D3D11_TEXTURE2D_DESC desc{};
					static_cast<ID3D11Texture2D*>(a_resource)->GetDesc(&desc);
					a_out.format = desc.Format;
					a_out.mips = desc.MipLevels ? desc.MipLevels : UINT(-1);  // 0 made the whole chain, -1 views all of it
					a_out.arraySize = desc.ArraySize;
					a_out.samples = desc.SampleDesc.Count;
					a_out.cube = (desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
					return true;
				}
			case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
				{
					D3D11_TEXTURE3D_DESC desc{};
					static_cast<ID3D11Texture3D*>(a_resource)->GetDesc(&desc);
					a_out.format = desc.Format;
					a_out.mips = desc.MipLevels ? desc.MipLevels : UINT(-1);  // 0 made the whole chain, -1 views all of it
					a_out.depth = desc.Depth;
					return true;
				}
			default:
				return false;
			}
		}

		/** @name A view with a null description covers the whole texture in its own format, as D3D11 makes it. */
		/** @{ */
		bool DefaultViewDesc(ID3D11Resource* a_resource, D3D11_SHADER_RESOURCE_VIEW_DESC& a_out)
		{
			ViewSource source;
			if (!ViewSourceOf(a_resource, source))
				return false;
			a_out = {};
			a_out.Format = source.format;
			const bool multisampled = source.samples > 1;
			switch (source.dimension) {
			case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
				if (source.arraySize > 1) {
					a_out.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
					a_out.Texture1DArray = { 0, source.mips, 0, source.arraySize };
				} else {
					a_out.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
					a_out.Texture1D = { 0, source.mips };
				}
				return true;
			case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
				a_out.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
				a_out.Texture3D = { 0, source.mips };
				return true;
			default:
				break;
			}
			if (source.cube) {
				a_out.ViewDimension = source.arraySize > 6 ? D3D11_SRV_DIMENSION_TEXTURECUBEARRAY : D3D11_SRV_DIMENSION_TEXTURECUBE;
				a_out.TextureCubeArray = { 0, source.mips, 0, source.arraySize / 6 };
			} else if (source.arraySize > 1) {
				a_out.ViewDimension = multisampled ? D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
				if (multisampled)
					a_out.Texture2DMSArray = { 0, source.arraySize };
				else
					a_out.Texture2DArray = { 0, source.mips, 0, source.arraySize };
			} else {
				a_out.ViewDimension = multisampled ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
				a_out.Texture2D = { 0, source.mips };
			}
			return true;
		}

		bool DefaultViewDesc(ID3D11Resource* a_resource, D3D11_RENDER_TARGET_VIEW_DESC& a_out)
		{
			ViewSource source;
			if (!ViewSourceOf(a_resource, source))
				return false;
			a_out = {};
			a_out.Format = source.format;
			const bool multisampled = source.samples > 1;
			switch (source.dimension) {
			case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
				if (source.arraySize > 1) {
					a_out.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
					a_out.Texture1DArray = { 0, 0, source.arraySize };
				} else {
					a_out.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
				}
				return true;
			case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
				a_out.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
				a_out.Texture3D = { 0, 0, source.depth };
				return true;
			default:
				break;
			}
			if (source.arraySize > 1) {
				a_out.ViewDimension = multisampled ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
				if (multisampled)
					a_out.Texture2DMSArray = { 0, source.arraySize };
				else
					a_out.Texture2DArray = { 0, 0, source.arraySize };
			} else {
				a_out.ViewDimension = multisampled ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
			}
			return true;
		}

		bool DefaultViewDesc(ID3D11Resource* a_resource, D3D11_DEPTH_STENCIL_VIEW_DESC& a_out)
		{
			ViewSource source;
			if (!ViewSourceOf(a_resource, source) || source.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D)
				return false;
			a_out = {};
			a_out.Format = source.format;
			const bool multisampled = source.samples > 1;
			if (source.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
				if (source.arraySize > 1) {
					a_out.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1DARRAY;
					a_out.Texture1DArray = { 0, 0, source.arraySize };
				} else {
					a_out.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1D;
				}
				return true;
			}
			if (source.arraySize > 1) {
				a_out.ViewDimension = multisampled ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
				if (multisampled)
					a_out.Texture2DMSArray = { 0, source.arraySize };
				else
					a_out.Texture2DArray = { 0, 0, source.arraySize };
			} else {
				a_out.ViewDimension = multisampled ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
			}
			return true;
		}

		bool DefaultViewDesc(ID3D11Resource* a_resource, D3D11_UNORDERED_ACCESS_VIEW_DESC& a_out)
		{
			ViewSource source;
			if (!ViewSourceOf(a_resource, source) || source.samples > 1)
				return false;
			a_out = {};
			a_out.Format = source.format;
			switch (source.dimension) {
			case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
				if (source.arraySize > 1) {
					a_out.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
					a_out.Texture1DArray = { 0, 0, source.arraySize };
				} else {
					a_out.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D;
				}
				return true;
			case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
				a_out.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
				a_out.Texture3D = { 0, 0, source.depth };
				return true;
			default:
				break;
			}
			if (source.arraySize > 1) {
				a_out.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
				a_out.Texture2DArray = { 0, 0, source.arraySize };
			} else {
				a_out.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			}
			return true;
		}
		/** @} */

		/** @brief A native view carries its resource's ORG resource and owner, so lookups through the view find them. */
		Options NativeViewOptions(const char* a_kind, ID3D11Resource* a_resource)
		{
			Options options;
			const auto* resource = Detail::CoreOf(a_resource);
			options.name = resource ? fmt::format("{} {}", resource->Name(), a_kind) : fmt::format("Native::{}", a_kind);
			options.graph = GraphResourceOf(a_resource);
			options.owner = OwnerOf(a_resource);
			return options;
		}

		/** @brief A native view. A null description works only on resources with a default here, else E_INVALIDARG. */
		template <class ViewDesc, class View, class Make>
		HRESULT MakeNativeView(ID3D11Resource* a_resource, const ViewDesc* a_desc, View** a_out, const char* a_kind, Make&& a_make)
		{
			if (!a_out || !a_resource)
				return E_INVALIDARG;
			*a_out = nullptr;
			ViewDesc desc{};
			if (a_desc)
				desc = *a_desc;
			else if (!DefaultViewDesc(a_resource, desc))
				return E_INVALIDARG;
			*a_out = a_make(a_resource, desc, NativeViewOptions(a_kind, a_resource)).detach();
			return S_OK;
		}

		/** @brief A plugin's view that writes an engine texture: the side device has no such texture, so the create fails. */
		void NoteEngineView(const void* a_caller, const char* a_method, ID3D11Resource* a_resource)
		{
			if (a_resource && IsHandle(a_resource) && !WrappedObject(a_resource) && ForeignDraws::NativeDevice(a_caller))
				PluginGaps::Note(a_caller, "ID3D11Device", a_method, "on an engine texture, which plugins cannot write, so it fails");
		}

		/** @brief Options for a native non-view object. The engine's debug name replaces the name later. */
		Options NativeOptions(const char* a_kind)
		{
			Options options;
			options.name = fmt::format("Native::{}", a_kind);
			return options;
		}

		/**
		 * @name State descriptions stored as D3D11 stores them. Readers convert every target and face, so parts the state ignores hold
		 * D3D11's defaults rather than the zeros the engine leaves. A value the state uses is checked by Valid* first, as D3D11 does.
		 */
		/** @{ */
		D3D11_BLEND_DESC NormalizedBlend(D3D11_BLEND_DESC a_desc)
		{
			for (UINT i = 0; i < 8; ++i) {
				auto& target = a_desc.RenderTarget[i];
				// Without independent blending every target is the first one's.
				if (!a_desc.IndependentBlendEnable && i > 0)
					target = a_desc.RenderTarget[0];
				if (!target.BlendEnable) {
					target.SrcBlend = target.SrcBlendAlpha = D3D11_BLEND_ONE;
					target.DestBlend = target.DestBlendAlpha = D3D11_BLEND_ZERO;
					target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
				}
				target.RenderTargetWriteMask &= D3D11_COLOR_WRITE_ENABLE_ALL;
			}
			return a_desc;
		}

		D3D11_DEPTH_STENCIL_DESC NormalizedDepthStencil(D3D11_DEPTH_STENCIL_DESC a_desc)
		{
			if (!a_desc.DepthEnable) {
				a_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
				a_desc.DepthFunc = D3D11_COMPARISON_ALWAYS;
			}
			if (!a_desc.StencilEnable) {
				a_desc.StencilReadMask = D3D11_DEFAULT_STENCIL_READ_MASK;
				a_desc.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
				for (auto* face : { &a_desc.FrontFace, &a_desc.BackFace })
					*face = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS };
			}
			return a_desc;
		}

		D3D11_SAMPLER_DESC NormalizedSampler(D3D11_SAMPLER_DESC a_desc)
		{
			// D3D11_FILTER bits: comparison reduction 0x80. Other filters ignore the comparison function.
			if ((static_cast<std::uint32_t>(a_desc.Filter) & 0x180) != 0x80 && !a_desc.ComparisonFunc)
				a_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
			a_desc.MaxAnisotropy = (std::max)(a_desc.MaxAnisotropy, 1u);
			return a_desc;
		}
		/** @} */

		/**
		 * @brief D3D11's refusal of a state description: E_INVALIDARG and no object, as D3D11 gives the engine. Logged once per kind
		 * and cause, since the engine does not report it.
		 */
		HRESULT RefuseState(const char* a_kind, const std::string& a_error, void** a_out)
		{
			static std::mutex lock;
			static std::unordered_set<std::string> logged;
			{
				const std::lock_guard guard(lock);
				if (logged.insert(fmt::format("{}: {}", a_kind, a_error)).second)
					logger::error("[ORG native] the engine's {} was refused as D3D11 refuses it: {} is not a D3D11 value", a_kind, a_error);
			}
			if (a_out)
				*a_out = nullptr;
			return E_INVALIDARG;
		}
	}

	// TW_DEVICE_SITE starts a device creation method and TW_FORWARD_OR_FAIL ends it. A guest handle forwards, and a native handle
	// without a service fails like every tripwire.
#define TW_DEVICE_SITE(Name)                                                                                          \
	void* const twCaller = const_cast<void*>(                                                                         \
		Detail::ThroughPatches(_ReturnAddress()));                                                                    \
	[[maybe_unused]] const Detail::CallSite twSite{ &core, static_cast<std::uint16_t>(Slot::Name), #Name, twCaller }; \
	const NativeServices* const twNative = NativeOf(core)
// Native mode: another plugin's creates go to its own D3D11 device (ForeignDraws' side device, DXVK on the native device), with
// handle arguments unwrapped; the engine's resources unwrap to null there.
#define TW_FOREIGN_DEVICE(Call)                                         \
	if (twNative)                                                      \
		if (auto* const twSide = ForeignDraws::NativeDevice(twCaller)) \
			return twSide->Call
// The same for a method that makes an object, which then answers GetDevice as every other one does.
#define TW_FOREIGN_CREATE(Call)                                         \
	if (twNative)                                                      \
		if (auto* const twSide = ForeignDraws::NativeDevice(twCaller)) \
			return ForeignDraws::Adopted(twSide->Call, a_out)
#define TW_FORWARD_OR_FAIL(Name, Out, ...)                                         \
	if (core.Enter(static_cast<std::uint16_t>(Slot::Name), #Name, twCaller))      \
		return static_cast<ID3D11Device*>(core.Wrapped())->Name(__VA_ARGS__);        \
	Detail::Zero(Out);                                                             \
	return E_FAIL

	HRESULT STDMETHODCALLTYPE DeviceHandle::QueryInterface(REFIID a_riid, void** a_out)
	{
		if (const auto* native = NativeOf(core); native && native->queryDxgiDevice && a_out &&
												 (a_riid == __uuidof(IDXGIDevice) || a_riid == __uuidof(IDXGIDevice1)))
			return native->queryDxgiDevice(a_riid, a_out);
		if (NativeOf(core) && a_out && a_riid == __uuidof(ID3D10Multithread) && ForeignDraws::IsForeign(Detail::ThroughPatches(_ReturnAddress())))
			return ForeignDraws::QueryMultithread(static_cast<ID3D11Device*>(this), a_out);
		if (NativeOf(core) && IsNativeUpgradeIid(a_riid))
			NoteUpgradeRefused(core, a_riid, _ReturnAddress());
		return Detail::QueryInterface(core, static_cast<ID3D11Device*>(this), kIids, a_riid, a_out, _ReturnAddress());
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateBuffer(const D3D11_BUFFER_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Buffer** a_out)
	{
		TW_DEVICE_SITE(CreateBuffer);
		TW_FOREIGN_CREATE(CreateBuffer(a_desc, a_data, a_out));
		if (twNative && twNative->createBuffer && a_desc && a_out)
			return twNative->createBuffer(*a_desc, a_data, a_out);
		TW_FORWARD_OR_FAIL(CreateBuffer, a_out, a_desc, a_data, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateTexture1D(const D3D11_TEXTURE1D_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture1D** a_out)
	{
		TW_DEVICE_SITE(CreateTexture1D);
		TW_FOREIGN_CREATE(CreateTexture1D(a_desc, a_data, a_out));
		if (twNative && twNative->createTexture1D && a_desc && a_out)
			return twNative->createTexture1D(*a_desc, a_data, a_out);
		TW_FORWARD_OR_FAIL(CreateTexture1D, a_out, a_desc, a_data, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateTexture3D(const D3D11_TEXTURE3D_DESC* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11Texture3D** a_out)
	{
		TW_DEVICE_SITE(CreateTexture3D);
		TW_FOREIGN_CREATE(CreateTexture3D(a_desc, a_data, a_out));
		if (twNative && twNative->createTexture3D && a_desc && a_out)
			return twNative->createTexture3D(*a_desc, a_data, a_out);
		TW_FORWARD_OR_FAIL(CreateTexture3D, a_out, a_desc, a_data, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateShaderResourceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
		ID3D11ShaderResourceView** a_out)
	{
		TW_DEVICE_SITE(CreateShaderResourceView);
		// An engine texture is read through its mirror there (ForeignDraws/EngineMirrors.h).
		if (twNative && ForeignDraws::NativeDevice(twCaller))
			return ForeignDraws::Adopted(ForeignDraws::CreateSideShaderResourceView(a_resource, a_desc, a_out), a_out);
		if (twNative && IsHandle(a_resource))
			return MakeNativeView(a_resource, a_desc, a_out, "SRV", [](ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC& d, Options&& o) {
				return ::RenderGraph::Engine::Tripwire::CreateShaderResourceView(r, d, std::move(o));
			});
		TW_FORWARD_OR_FAIL(CreateShaderResourceView, a_out, Detail::UnwrapAt(a_resource, twSite), a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateUnorderedAccessView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC* a_desc,
		ID3D11UnorderedAccessView** a_out)
	{
		TW_DEVICE_SITE(CreateUnorderedAccessView);
		NoteEngineView(twCaller, "CreateUnorderedAccessView", a_resource);
		TW_FOREIGN_CREATE(CreateUnorderedAccessView(ForeignDraws::Plain(a_resource), a_desc, a_out));
		if (twNative && IsHandle(a_resource))
			return MakeNativeView(a_resource, a_desc, a_out, "UAV", [](ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC& d, Options&& o) {
				return ::RenderGraph::Engine::Tripwire::CreateUnorderedAccessView(r, d, std::move(o));
			});
		TW_FORWARD_OR_FAIL(CreateUnorderedAccessView, a_out, Detail::UnwrapAt(a_resource, twSite), a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateRenderTargetView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC* a_desc,
		ID3D11RenderTargetView** a_out)
	{
		TW_DEVICE_SITE(CreateRenderTargetView);
		NoteEngineView(twCaller, "CreateRenderTargetView", a_resource);
		TW_FOREIGN_CREATE(CreateRenderTargetView(ForeignDraws::Plain(a_resource), a_desc, a_out));
		if (twNative && IsHandle(a_resource))
			return MakeNativeView(a_resource, a_desc, a_out, "RTV", [](ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC& d, Options&& o) {
				return ::RenderGraph::Engine::Tripwire::CreateRenderTargetView(r, d, std::move(o));
			});
		TW_FORWARD_OR_FAIL(CreateRenderTargetView, a_out, Detail::UnwrapAt(a_resource, twSite), a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc,
		ID3D11DepthStencilView** a_out)
	{
		TW_DEVICE_SITE(CreateDepthStencilView);
		if (twNative && ForeignDraws::NativeDevice(twCaller))
			return ForeignDraws::Adopted(ForeignDraws::CreateSideDepthStencilView(a_resource, a_desc, a_out), a_out);
		if (twNative && IsHandle(a_resource))
			return MakeNativeView(a_resource, a_desc, a_out, "DSV", [](ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC& d, Options&& o) {
				return ::RenderGraph::Engine::Tripwire::CreateDepthStencilView(r, d, std::move(o));
			});
		TW_FORWARD_OR_FAIL(CreateDepthStencilView, a_out, Detail::UnwrapAt(a_resource, twSite), a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* a_elements, UINT a_count, const void* a_bytecode,
		SIZE_T a_length, ID3D11InputLayout** a_out)
	{
		TW_DEVICE_SITE(CreateInputLayout);
		TW_FOREIGN_CREATE(CreateInputLayout(a_elements, a_count, a_bytecode, a_length, a_out));
		if (twNative && a_out && (a_elements || !a_count)) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreateInputLayout(std::span<const D3D11_INPUT_ELEMENT_DESC>(a_elements, a_count), NativeOptions("InputLayout"))
			             .detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateInputLayout, a_out, a_elements, a_count, a_bytecode, a_length, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateVertexShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11VertexShader** a_out)
	{
		TW_DEVICE_SITE(CreateVertexShader);
		TW_FOREIGN_CREATE(CreateVertexShader(a_bytecode, a_length, nullptr, a_out));
		if (twNative && a_out && a_bytecode) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreateVertexShader(NativeOptions("VertexShader")).detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateVertexShader, a_out, a_bytecode, a_length, Detail::UnwrapAt(a_linkage, twSite), a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreatePixelShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11PixelShader** a_out)
	{
		TW_DEVICE_SITE(CreatePixelShader);
		TW_FOREIGN_CREATE(CreatePixelShader(a_bytecode, a_length, nullptr, a_out));
		if (twNative && a_out && a_bytecode) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreatePixelShader(NativeOptions("PixelShader")).detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreatePixelShader, a_out, a_bytecode, a_length, Detail::UnwrapAt(a_linkage, twSite), a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateComputeShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11ComputeShader** a_out)
	{
		TW_DEVICE_SITE(CreateComputeShader);
		TW_FOREIGN_CREATE(CreateComputeShader(a_bytecode, a_length, nullptr, a_out));
		if (twNative && a_out && a_bytecode) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreateComputeShader(NativeOptions("ComputeShader")).detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateComputeShader, a_out, a_bytecode, a_length, Detail::UnwrapAt(a_linkage, twSite), a_out);
	}

	namespace
	{
		/**
		 * @brief A native device's class linkage. FX11 makes one for every effect and passes it to each shader it creates. The native
		 * shaders ignore it, and no preset uses HLSL classes, so it makes no class instances.
		 */
		class NullClassLinkage final : public ID3D11ClassLinkage
		{
		public:
			// It holds the device, as D3D11's linkage does.
			explicit NullClassLinkage(ID3D11Device* a_device) { device.copy_from(a_device); }

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_riid == __uuidof(IUnknown) || a_riid == __uuidof(ID3D11DeviceChild) || a_riid == __uuidof(ID3D11ClassLinkage)) {
					*a_out = static_cast<ID3D11ClassLinkage*>(this);
					AddRef();
					return S_OK;
				}
				*a_out = nullptr;
				return E_NOINTERFACE;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = --references;
				if (left == 0)
					delete this;
				return left;
			}
			void STDMETHODCALLTYPE GetDevice(ID3D11Device** a_out) override
			{
				if (!a_out)
					return;
				*a_out = device.get();
				if (*a_out)
					(*a_out)->AddRef();
			}
			// FX11 only names it (SetDebugObjectName). Nothing reads names back.
			HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT* a_size, void*) override
			{
				if (a_size)
					*a_size = 0;
				return DXGI_ERROR_NOT_FOUND;
			}
			HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
			HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
			HRESULT STDMETHODCALLTYPE GetClassInstance(LPCSTR, UINT, ID3D11ClassInstance** a_out) override
			{
				if (a_out)
					*a_out = nullptr;
				return E_NOTIMPL;
			}
			HRESULT STDMETHODCALLTYPE CreateClassInstance(LPCSTR, UINT, UINT, UINT, UINT, ID3D11ClassInstance** a_out) override
			{
				if (a_out)
					*a_out = nullptr;
				return E_NOTIMPL;
			}

		private:
			std::atomic<ULONG> references{ 1 };
			winrt::com_ptr<ID3D11Device> device{ nullptr };
		};
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateClassLinkage(ID3D11ClassLinkage** a_out)
	{
		TW_DEVICE_SITE(CreateClassLinkage);
		if (twNative && a_out) {
			*a_out = new NullClassLinkage(static_cast<ID3D11Device*>(this));
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateClassLinkage, a_out, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateBlendState(const D3D11_BLEND_DESC* a_desc, ID3D11BlendState** a_out)
	{
		TW_DEVICE_SITE(CreateBlendState);
		TW_FOREIGN_CREATE(CreateBlendState(a_desc, a_out));
		if (twNative && a_out && a_desc) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreateBlendState(NormalizedBlend(*a_desc), NativeOptions("BlendState")).detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateBlendState, a_out, a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* a_desc, ID3D11DepthStencilState** a_out)
	{
		TW_DEVICE_SITE(CreateDepthStencilState);
		TW_FOREIGN_CREATE(CreateDepthStencilState(a_desc, a_out));
		if (twNative && a_out && a_desc) {
			if (std::string error; !::RenderGraph::Engine::Pipeline::ValidDepthStencil(*a_desc, error))
				return RefuseState("depth stencil state", error, reinterpret_cast<void**>(a_out));
			*a_out = ::RenderGraph::Engine::Tripwire::CreateDepthStencilState(NormalizedDepthStencil(*a_desc), NativeOptions("DepthStencilState")).detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateDepthStencilState, a_out, a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateRasterizerState(const D3D11_RASTERIZER_DESC* a_desc, ID3D11RasterizerState** a_out)
	{
		TW_DEVICE_SITE(CreateRasterizerState);
		TW_FOREIGN_CREATE(CreateRasterizerState(a_desc, a_out));
		if (twNative && a_out && a_desc) {
			if (std::string error; !::RenderGraph::Engine::Pipeline::ValidRasterizer(*a_desc, error))
				return RefuseState("rasterizer state", error, reinterpret_cast<void**>(a_out));
			*a_out = ::RenderGraph::Engine::Tripwire::CreateRasterizerState(*a_desc, NativeOptions("RasterizerState")).detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateRasterizerState, a_out, a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateSamplerState(const D3D11_SAMPLER_DESC* a_desc, ID3D11SamplerState** a_out)
	{
		TW_DEVICE_SITE(CreateSamplerState);
		TW_FOREIGN_CREATE(CreateSamplerState(a_desc, a_out));
		if (twNative && a_out && a_desc) {
			if (std::string error; !::RenderGraph::Engine::Pipeline::ValidSampler(*a_desc, error))
				return RefuseState("sampler state", error, reinterpret_cast<void**>(a_out));
			*a_out = ::RenderGraph::Engine::Tripwire::CreateSamplerState(NormalizedSampler(*a_desc), NativeOptions("SamplerState")).detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateSamplerState, a_out, a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateQuery(const D3D11_QUERY_DESC* a_desc, ID3D11Query** a_out)
	{
		TW_DEVICE_SITE(CreateQuery);
		TW_FOREIGN_CREATE(CreateQuery(a_desc, a_out));
		if (twNative && a_out && a_desc) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreateQuery(*a_desc, NativeOptions("Query")).detach();
			return S_OK;
		}
		TW_FORWARD_OR_FAIL(CreateQuery, a_out, a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CheckMultisampleQualityLevels(DXGI_FORMAT a_format, UINT a_sampleCount, UINT* a_levels)
	{
		TW_DEVICE_SITE(CheckMultisampleQualityLevels);
		// Native mode: another plugin's multisampled targets are made on its own device, so that device answers.
		TW_FOREIGN_DEVICE(CheckMultisampleQualityLevels(a_format, a_sampleCount, a_levels));
		TW_FORWARD_OR_FAIL(CheckMultisampleQualityLevels, a_levels, a_format, a_sampleCount, a_levels);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateDeferredContext(UINT a_flags, ID3D11DeviceContext** a_out)
	{
		TW_DEVICE_SITE(CreateDeferredContext);
		// Native Vulkan: another plugin's deferred context is one of its own device's, like its resources. It records there with its own
		// objects, and the command list it ends with runs where it executes it: on the engine's context that is the thread's foreign
		// list (ForeignDraws), on its own device. Magelight UI records its pages on a thread of its own this way. On D3D12 its frame
		// faulted inside D3D11On12 with such lists, so there the call fails as before and Magelight runs its pages in its frame.
		if (twNative && !::RenderGraph::Backend::IsD3D12())
			if (auto* const side = ForeignDraws::NativeDevice(twCaller)) {
				const HRESULT result = ForeignDraws::Adopted(side->CreateDeferredContext(a_flags, a_out), a_out);
				// The plugin ends its lists on that context itself, so their class is taken from an empty one.
				if (winrt::com_ptr<ID3D11CommandList> empty; SUCCEEDED(result) && a_out && *a_out && SUCCEEDED((*a_out)->FinishCommandList(FALSE, empty.put())))
					ForeignDraws::AdoptSideObject(empty.get());
				return result;
			}
		TW_FORWARD_OR_FAIL(CreateDeferredContext, a_out, a_flags, a_out);
	}

	// The engine makes none of these, so a native handle has them for other plugins only.
	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateGeometryShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11GeometryShader** a_out)
	{
		TW_DEVICE_SITE(CreateGeometryShader);
		TW_FOREIGN_CREATE(CreateGeometryShader(a_bytecode, a_length, nullptr, a_out));
		TW_FORWARD_OR_FAIL(CreateGeometryShader, a_out, a_bytecode, a_length, Detail::UnwrapAt(a_linkage, twSite), a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateGeometryShaderWithStreamOutput(const void* a_bytecode, SIZE_T a_length, const D3D11_SO_DECLARATION_ENTRY* a_entries, UINT a_entryCount,
		const UINT* a_strides, UINT a_strideCount, UINT a_stream, ID3D11ClassLinkage* a_linkage, ID3D11GeometryShader** a_out)
	{
		TW_DEVICE_SITE(CreateGeometryShaderWithStreamOutput);
		TW_FOREIGN_CREATE(CreateGeometryShaderWithStreamOutput(a_bytecode, a_length, a_entries, a_entryCount, a_strides, a_strideCount, a_stream, nullptr, a_out));
		TW_FORWARD_OR_FAIL(CreateGeometryShaderWithStreamOutput, a_out, a_bytecode, a_length, a_entries, a_entryCount, a_strides, a_strideCount, a_stream,
			Detail::UnwrapAt(a_linkage, twSite), a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateHullShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11HullShader** a_out)
	{
		TW_DEVICE_SITE(CreateHullShader);
		TW_FOREIGN_CREATE(CreateHullShader(a_bytecode, a_length, nullptr, a_out));
		TW_FORWARD_OR_FAIL(CreateHullShader, a_out, a_bytecode, a_length, Detail::UnwrapAt(a_linkage, twSite), a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateDomainShader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage* a_linkage, ID3D11DomainShader** a_out)
	{
		TW_DEVICE_SITE(CreateDomainShader);
		TW_FOREIGN_CREATE(CreateDomainShader(a_bytecode, a_length, nullptr, a_out));
		TW_FORWARD_OR_FAIL(CreateDomainShader, a_out, a_bytecode, a_length, Detail::UnwrapAt(a_linkage, twSite), a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreatePredicate(const D3D11_QUERY_DESC* a_desc, ID3D11Predicate** a_out)
	{
		TW_DEVICE_SITE(CreatePredicate);
		TW_FOREIGN_CREATE(CreatePredicate(a_desc, a_out));
		TW_FORWARD_OR_FAIL(CreatePredicate, a_out, a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateCounter(const D3D11_COUNTER_DESC* a_desc, ID3D11Counter** a_out)
	{
		TW_DEVICE_SITE(CreateCounter);
		TW_FOREIGN_CREATE(CreateCounter(a_desc, a_out));
		TW_FORWARD_OR_FAIL(CreateCounter, a_out, a_desc, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::OpenSharedResource(HANDLE a_handle, REFIID a_riid, void** a_out)
	{
		TW_DEVICE_SITE(OpenSharedResource);
		if (auto* const side = twNative ? ForeignDraws::NativeDevice(twCaller) : nullptr) {
			const HRESULT result = side->OpenSharedResource(a_handle, a_riid, a_out);
			if (winrt::com_ptr<ID3D11DeviceChild> child; SUCCEEDED(result) && a_out && *a_out && SUCCEEDED(static_cast<IUnknown*>(*a_out)->QueryInterface(IID_PPV_ARGS(child.put()))))
				ForeignDraws::AdoptSideObject(child.get());
			return result;
		}
		TW_FORWARD_OR_FAIL(OpenSharedResource, a_out, a_handle, a_riid, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CheckCounter(const D3D11_COUNTER_DESC* a_desc, D3D11_COUNTER_TYPE* a_type, UINT* a_active, LPSTR a_name,
		UINT* a_nameLength, LPSTR a_units, UINT* a_unitsLength, LPSTR a_description, UINT* a_descriptionLength)
	{
		TW_DEVICE_SITE(CheckCounter);
		TW_FOREIGN_DEVICE(CheckCounter(a_desc, a_type, a_active, a_name, a_nameLength, a_units, a_unitsLength, a_description, a_descriptionLength));
		if (core.Enter(twSite.slot, twSite.method, twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())
			    ->CheckCounter(a_desc, a_type, a_active, a_name, a_nameLength, a_units, a_unitsLength, a_description, a_descriptionLength);
		Detail::ZeroAt(a_name, a_nameLength);
		Detail::ZeroAt(a_units, a_unitsLength);
		Detail::ZeroAt(a_description, a_descriptionLength);
		Detail::Zero(a_type);
		Detail::Zero(a_active);
		Detail::Zero(a_nameLength);
		Detail::Zero(a_unitsLength);
		Detail::Zero(a_descriptionLength);
		return E_FAIL;
	}

	void STDMETHODCALLTYPE DeviceHandle::CheckCounterInfo(D3D11_COUNTER_INFO* a_info)
	{
		TW_DEVICE_SITE(CheckCounterInfo);
		TW_FOREIGN_DEVICE(CheckCounterInfo(a_info));
		if (core.Enter(twSite.slot, twSite.method, twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())->CheckCounterInfo(a_info);
		Detail::Zero(a_info);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::SetExceptionMode(UINT a_flags)
	{
		TW_DEVICE_SITE(SetExceptionMode);
		TW_FOREIGN_DEVICE(SetExceptionMode(a_flags));
		if (core.Enter(twSite.slot, twSite.method, twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())->SetExceptionMode(a_flags);
		return E_FAIL;
	}

	UINT STDMETHODCALLTYPE DeviceHandle::GetExceptionMode()
	{
		TW_DEVICE_SITE(GetExceptionMode);
		TW_FOREIGN_DEVICE(GetExceptionMode());
		if (core.Enter(twSite.slot, twSite.method, twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())->GetExceptionMode();
		return 0;
	}

#undef TW_FORWARD_OR_FAIL
#undef TW_FOREIGN_CREATE
#undef TW_FOREIGN_DEVICE

	D3D_FEATURE_LEVEL STDMETHODCALLTYPE DeviceHandle::GetFeatureLevel()
	{
		TW_DEVICE_SITE(GetFeatureLevel);
		if (twNative)
			return D3D_FEATURE_LEVEL_11_1;
		if (core.Enter(static_cast<std::uint16_t>(Slot::GetFeatureLevel), "GetFeatureLevel", twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())->GetFeatureLevel();
		return D3D_FEATURE_LEVEL{};
	}

	UINT STDMETHODCALLTYPE DeviceHandle::GetCreationFlags()
	{
		TW_DEVICE_SITE(GetCreationFlags);
		if (twNative)
			return 0;
		if (core.Enter(static_cast<std::uint16_t>(Slot::GetCreationFlags), "GetCreationFlags", twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())->GetCreationFlags();
		return 0;
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::GetDeviceRemovedReason()
	{
		TW_DEVICE_SITE(GetDeviceRemovedReason);
		// A lost Vulkan device shows in BasicRHI's device-loss report and the graph's stop, not here.
		if (twNative)
			return S_OK;
		if (core.Enter(static_cast<std::uint16_t>(Slot::GetDeviceRemovedReason), "GetDeviceRemovedReason", twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())->GetDeviceRemovedReason();
		return E_FAIL;
	}

#undef TW_DEVICE_SITE

	// The forwarding branch serves a wrapping swap chain handle.
#define TW_SWAP_CHAIN_SITE(Name)                       \
	void* const twCaller = _ReturnAddress();           \
	const NativeServices* const twNative = NativeOf(core); \
	constexpr auto twSlot = static_cast<std::uint16_t>(Slot::Name)

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetDevice(REFIID a_riid, void** a_out)
	{
		TW_SWAP_CHAIN_SITE(GetDevice);
		// Overlays take the device to draw with from the swap chain they present on.
		if (twNative)
			if (auto* const device = EngineDevice())
				return device->QueryInterface(a_riid, a_out);
		if (core.Enter(twSlot, "GetDevice", twCaller))
			return static_cast<IDXGISwapChain*>(core.Wrapped())->GetDevice(a_riid, a_out);
		Detail::Zero(a_out);
		return E_FAIL;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetDesc(DXGI_SWAP_CHAIN_DESC* a_out)
	{
		if (!a_out)
			return E_INVALIDARG;
		// After a resize the native swap chain's size and format are the current ones.
		if (const auto* native = NativeOf(core); native && native->getDesc)
			return native->getDesc(a_out);
		*a_out = desc;
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::Present(UINT a_syncInterval, UINT a_flags)
	{
		TW_SWAP_CHAIN_SITE(Present);
		if (Native::PluginPresents::Running())
			return Native::PluginPresents::Answer();
		if (twNative)
			Native::PluginPresents::NotePresent();
		if (twNative && twNative->present)
			return twNative->present(a_syncInterval, a_flags);
		if (core.Enter(twSlot, "Present", twCaller))
			return static_cast<IDXGISwapChain*>(core.Wrapped())->Present(a_syncInterval, a_flags);
		return E_FAIL;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetBuffer(UINT a_buffer, REFIID a_riid, void** a_out)
	{
		TW_SWAP_CHAIN_SITE(GetBuffer);
		if (twNative)
			if (const HRESULT twResult = ForeignDraws::NativeBackBuffer(twCaller, a_riid, a_out); twResult != E_NOINTERFACE)
				return twResult;
		if (twNative && twNative->getBuffer)
			return twNative->getBuffer(a_buffer, a_riid, a_out);
		if (core.Enter(twSlot, "GetBuffer", twCaller))
			return static_cast<IDXGISwapChain*>(core.Wrapped())->GetBuffer(a_buffer, a_riid, a_out);
		Detail::Zero(a_out);
		return E_FAIL;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::ResizeBuffers(UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags)
	{
		TW_SWAP_CHAIN_SITE(ResizeBuffers);
		// The render thread draws beside the game thread's call of plugins' Present hooks, and the swap chain follows the window by itself.
		// Only the size it has already is accepted.
		if (twNative && twNative->getDesc && Native::PluginPresents::Running()) {
			DXGI_SWAP_CHAIN_DESC current{};
			if (SUCCEEDED(twNative->getDesc(&current)) && ((!a_width && !a_height) || (a_width == current.BufferDesc.Width && a_height == current.BufferDesc.Height)))
				return S_OK;
			PluginGaps::Note(twCaller, "IDXGISwapChain", "ResizeBuffers", "from a Present hook, where the swap chain keeps the window's size");
			return DXGI_ERROR_INVALID_CALL;
		}
		if (twNative && twNative->resizeBuffers)
			return twNative->resizeBuffers(a_count, a_width, a_height, a_format, a_flags);
		if (core.Enter(twSlot, "ResizeBuffers", twCaller))
			return static_cast<IDXGISwapChain*>(core.Wrapped())->ResizeBuffers(a_count, a_width, a_height, a_format, a_flags);
		return E_FAIL;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetFullscreenState(BOOL* a_fullscreen, IDXGIOutput** a_target)
	{
		TW_SWAP_CHAIN_SITE(GetFullscreenState);
		// Native mode presents to a borderless window only, so the engine never tries exclusive fullscreen.
		if (twNative) {
			if (a_fullscreen)
				*a_fullscreen = FALSE;
			Detail::Zero(a_target);
			return S_OK;
		}
		if (core.Enter(twSlot, "GetFullscreenState", twCaller))
			return static_cast<IDXGISwapChain*>(core.Wrapped())->GetFullscreenState(a_fullscreen, a_target);
		Detail::Zero(a_fullscreen);
		Detail::Zero(a_target);
		return E_FAIL;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::SetFullscreenState(BOOL a_fullscreen, IDXGIOutput* a_target)
	{
		TW_SWAP_CHAIN_SITE(SetFullscreenState);
		if (twNative) {
			if (a_fullscreen) {
				static std::atomic_flag logged;
				if (!logged.test_and_set())
					logger::info("[ORG native] the engine asked for exclusive fullscreen; native mode stays in the borderless window");
			}
			return S_OK;
		}
		if (core.Enter(twSlot, "SetFullscreenState", twCaller))
			return static_cast<IDXGISwapChain*>(core.Wrapped())->SetFullscreenState(a_fullscreen, Unwrap(a_target));
		return E_FAIL;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::ResizeTarget(const DXGI_MODE_DESC* a_parameters)
	{
		TW_SWAP_CHAIN_SITE(ResizeTarget);
		// The window keeps its size. The engine's next resize follows it via WM_WINDOWPOSCHANGED, as with fake fullscreen.
		if (twNative)
			return S_OK;
		if (core.Enter(twSlot, "ResizeTarget", twCaller))
			return static_cast<IDXGISwapChain*>(core.Wrapped())->ResizeTarget(a_parameters);
		return E_FAIL;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetContainingOutput(IDXGIOutput** a_out)
	{
		TW_SWAP_CHAIN_SITE(GetContainingOutput);
		if (twNative && twNative->getContainingOutput)
			return twNative->getContainingOutput(a_out);
		if (core.Enter(twSlot, "GetContainingOutput", twCaller))
			return static_cast<IDXGISwapChain*>(core.Wrapped())->GetContainingOutput(a_out);
		Detail::Zero(a_out);
		return E_FAIL;
	}

#undef TW_SWAP_CHAIN_SITE

	HRESULT STDMETHODCALLTYPE DeviceHandle::CheckFeatureSupport(D3D11_FEATURE a_feature, void* a_data, UINT a_size)
	{
		void* const twCaller = _ReturnAddress();
		if (const auto* native = NativeOf(core); native && native->checkFeatureSupport)
			return native->checkFeatureSupport(a_feature, a_data, a_size);
		if (core.Enter(static_cast<std::uint16_t>(Slot::CheckFeatureSupport), "CheckFeatureSupport", twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())->CheckFeatureSupport(a_feature, a_data, a_size);
		Detail::ZeroBytes(a_data, a_size);
		return E_FAIL;
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CheckFormatSupport(DXGI_FORMAT a_format, UINT* a_support)
	{
		void* const twCaller = _ReturnAddress();
		if (const auto* native = NativeOf(core); native && native->checkFormatSupport)
			return native->checkFormatSupport(a_format, a_support);
		if (core.Enter(static_cast<std::uint16_t>(Slot::CheckFormatSupport), "CheckFormatSupport", twCaller))
			return static_cast<ID3D11Device*>(core.Wrapped())->CheckFormatSupport(a_format, a_support);
		Detail::Zero(a_support);
		return E_FAIL;
	}

}
