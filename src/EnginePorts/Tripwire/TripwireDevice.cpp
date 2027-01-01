#include "EnginePorts/Pipeline/StateConversion.h"
#include "EnginePorts/Tripwire/ForeignDraws/SideMemory.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "EnginePorts/Tripwire/TripwireInternal.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "TextureStreaming/Streamer.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_set>

namespace RenderGraph::Engine::Tripwire
{
	namespace
	{
		// For performance. The engine asks for 16.
		constexpr UINT kMaxSamplerAnisotropy = 8;

		struct ViewSource
		{
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			UINT mips = 1;  // -1 for a whole chain made with a count of 0
			UINT arraySize = 1, depth = 1, samples = 1;
			bool cube = false;
		};

		bool ViewSourceOf(ID3D11Resource* a_resource, ViewSource& a_out)
		{
			a_resource->GetType(&a_out.dimension);
			return Detail::WithDescription(a_resource, [&]<class Desc>(const Desc& a_desc, auto) {
				if constexpr (std::is_same_v<Desc, D3D11_BUFFER_DESC>) {
					return false;
				} else {
					a_out.format = a_desc.Format;
					a_out.mips = a_desc.MipLevels ? a_desc.MipLevels : UINT(-1);
					if constexpr (std::is_same_v<Desc, D3D11_TEXTURE3D_DESC>)
						a_out.depth = a_desc.Depth;
					else
						a_out.arraySize = a_desc.ArraySize;
					if constexpr (std::is_same_v<Desc, D3D11_TEXTURE2D_DESC>) {
						a_out.samples = a_desc.SampleDesc.Count;
						a_out.cube = (a_desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
					}
					return true;
				}
			});
		}

		/** @name As D3D11 does, a view with a null description covers the whole texture in its own format. */
		/** @{ */
		/** @brief The kind of view that covers the texture. Cube maps count as arrays. */
		D3D11_SRV_DIMENSION WholeDimension(const ViewSource& a_source)
		{
			const bool array = a_source.arraySize > 1;
			if (a_source.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D)
				return D3D11_SRV_DIMENSION_TEXTURE3D;
			if (a_source.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D)
				return array ? D3D11_SRV_DIMENSION_TEXTURE1DARRAY : D3D11_SRV_DIMENSION_TEXTURE1D;
			if (a_source.samples > 1)
				return array ? D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D11_SRV_DIMENSION_TEXTURE2DMS;
			return array ? D3D11_SRV_DIMENSION_TEXTURE2DARRAY : D3D11_SRV_DIMENSION_TEXTURE2D;
		}

		bool DefaultViewDesc(ID3D11Resource* a_resource, D3D11_SHADER_RESOURCE_VIEW_DESC& a_out)
		{
			ViewSource source;
			if (!ViewSourceOf(a_resource, source))
				return false;
			a_out = {};
			a_out.Format = source.format;
			a_out.ViewDimension = WholeDimension(source);
			if (source.cube) {
				a_out.ViewDimension = source.arraySize > 6 ? D3D11_SRV_DIMENSION_TEXTURECUBEARRAY : D3D11_SRV_DIMENSION_TEXTURECUBE;
				a_out.TextureCubeArray = { 0, source.mips, 0, source.arraySize / 6 };
			} else if (a_out.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY) {
				a_out.Texture2DMSArray = { 0, source.arraySize };
			} else if (source.arraySize > 1) {
				a_out.Texture2DArray = { 0, source.mips, 0, source.arraySize };  // laid out as Texture1DArray
			} else {
				a_out.Texture2D = { 0, source.mips };  // laid out as Texture1D and Texture3D
			}
			return true;
		}

		// The other views' enums number the dimensions as SRVs do, depth stencil views one lower.
		static_assert(int(D3D11_RTV_DIMENSION_TEXTURE1D) == int(D3D11_SRV_DIMENSION_TEXTURE1D) && int(D3D11_RTV_DIMENSION_TEXTURE3D) == int(D3D11_SRV_DIMENSION_TEXTURE3D));
		static_assert(int(D3D11_UAV_DIMENSION_TEXTURE2DARRAY) == int(D3D11_SRV_DIMENSION_TEXTURE2DARRAY) &&
					  int(D3D11_UAV_DIMENSION_TEXTURE3D) == int(D3D11_SRV_DIMENSION_TEXTURE3D));
		static_assert(D3D11_DSV_DIMENSION_TEXTURE1D + 1 == int(D3D11_SRV_DIMENSION_TEXTURE1D) &&
					  D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY + 1 == int(D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY));

		/** @brief For render target, depth stencil and unordered access views, which show one mip. */
		template <class ViewDesc>
		bool DefaultViewDesc(ID3D11Resource* a_resource, ViewDesc& a_out)
		{
			constexpr bool depthStencil = std::is_same_v<ViewDesc, D3D11_DEPTH_STENCIL_VIEW_DESC>;
			constexpr bool unordered = std::is_same_v<ViewDesc, D3D11_UNORDERED_ACCESS_VIEW_DESC>;
			ViewSource source;
			if (!ViewSourceOf(a_resource, source) || (unordered && source.samples > 1))
				return false;
			const auto dimension = WholeDimension(source);
			if (depthStencil && dimension == D3D11_SRV_DIMENSION_TEXTURE3D)
				return false;
			a_out = {};
			a_out.Format = source.format;
			a_out.ViewDimension = static_cast<decltype(a_out.ViewDimension)>(dimension - (depthStencil ? 1 : 0));
			if (dimension == D3D11_SRV_DIMENSION_TEXTURE3D) {
				if constexpr (!depthStencil)
					a_out.Texture3D = { 0, 0, source.depth };
			} else if (dimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY) {
				if constexpr (!unordered)
					a_out.Texture2DMSArray = { 0, source.arraySize };
			} else if (source.arraySize > 1) {
				a_out.Texture2DArray = { 0, 0, source.arraySize };  // laid out as Texture1DArray
			}
			return true;
		}
		/** @} */

		/** @brief A native view carries its resource's ORG resource and owner, so lookups through the view find them. */
		Options NativeViewOptions(const char* a_kind, ID3D11Resource* a_resource)
		{
			const auto* resource = Detail::CoreOf(a_resource);
			return { .name = resource ? fmt::format("{} {}", resource->Name(), a_kind) : fmt::format("Native::{}", a_kind),
				.graph = GraphResourceOf(a_resource),
				.owner = OwnerOf(a_resource) };
		}

		/** @brief E_INVALIDARG for a null description of a resource without a default here. */
		template <class ViewDesc, class View>
		HRESULT MakeNativeView(ID3D11Resource* a_resource, const ViewDesc* a_desc, View** a_out, const char* a_kind,
			winrt::com_ptr<View> (*a_make)(ID3D11Resource*, const ViewDesc&, Options, View*))
		{
			if (!a_out || !a_resource)
				return E_INVALIDARG;
			*a_out = nullptr;
			ViewDesc desc{};
			if (a_desc)
				desc = *a_desc;
			else if (!DefaultViewDesc(a_resource, desc))
				return E_INVALIDARG;
			*a_out = a_make(a_resource, desc, NativeViewOptions(a_kind, a_resource), nullptr).detach();
			return S_OK;
		}

		/** @brief A plugin's description with the parts it leaves to D3D11 filled in: the texture's own format, and the mips down to the last. */
		D3D11_SHADER_RESOURCE_VIEW_DESC FullViewDesc(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc)
		{
			auto desc = a_desc;
			ViewSource source;
			if (!ViewSourceOf(a_resource, source))
				return desc;
			if (desc.Format == DXGI_FORMAT_UNKNOWN)
				desc.Format = source.format;
			// The 2D, array and cube descriptions all start with these two.
			if (desc.Texture2D.MipLevels == ~0u && desc.Texture2D.MostDetailedMip < source.mips)
				desc.Texture2D.MipLevels = source.mips - desc.Texture2D.MostDetailedMip;
			return desc;
		}

		/** @brief An engine texture that is no render graph resource: a streamed texture's shell, or one in a format the graph can't have. */
		bool IsTexture2DWithoutGraph(ID3D11Resource* a_resource)
		{
			if (!a_resource || !IsHandle(a_resource) || GraphResourceOf(a_resource))
				return false;
			D3D11_RESOURCE_DIMENSION dimension{};
			a_resource->GetType(&dimension);
			return dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D;
		}

		/** @brief The side device has no engine textures, so a plugin's view that writes one fails. */
		void NoteEngineView(const void* a_caller, const char* a_method, ID3D11Resource* a_resource)
		{
			if (a_resource && IsHandle(a_resource) && !WrappedObject(a_resource) && ForeignDraws::NativeDevice(a_caller))
				PluginGaps::Note(a_caller, "ID3D11Device", a_method, "on an engine texture, which plugins cannot write, so it fails");
		}

		/** @brief The engine's debug name replaces this one later. */
		Options NativeOptions(const char* a_kind) { return { .name = fmt::format("Native::{}", a_kind) }; }

		/**
		 * @name State descriptions as D3D11 stores them. Readers convert every target and face, so parts the state ignores hold D3D11's defaults
		 * rather than the zeros the engine leaves.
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
			// Without a comparison reduction (0x80) the comparison function is ignored.
			if ((static_cast<std::uint32_t>(a_desc.Filter) & 0x180) != 0x80 && !a_desc.ComparisonFunc)
				a_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
			a_desc.MaxAnisotropy = (std::max)(a_desc.MaxAnisotropy, 1u);
			return a_desc;
		}
		/** @} */

		/** @brief As D3D11 refuses it: E_INVALIDARG and no object. Logged once per kind and cause, since the engine does not report it. */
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

// Another plugin's creates go to the side device, with handle arguments unwrapped. The engine's resources unwrap to null there.
#define TW_FOREIGN_DEVICE(Call)                                    \
	if (auto* const twSide = ForeignDraws::NativeDevice(twCaller)) \
	return twSide->Call
// For a method that makes an object.
#define TW_FOREIGN_CREATE(Call)                                    \
	if (auto* const twSide = ForeignDraws::NativeDevice(twCaller)) \
	return ForeignDraws::Adopted(twSide->Call, a_out)

	HRESULT STDMETHODCALLTYPE DeviceHandle::QueryInterface(REFIID a_riid, void** a_out)
	{
		if (a_out && (a_riid == __uuidof(IDXGIDevice) || a_riid == __uuidof(IDXGIDevice1)))
			return Detail::Services().queryDxgiDevice(a_riid, a_out);
		if (a_out && a_riid == __uuidof(ID3D10Multithread) && ForeignDraws::IsForeign(Detail::ThroughPatches(_ReturnAddress())))
			return ForeignDraws::QueryMultithread(static_cast<ID3D11Device*>(this), a_out);
		if (IsNativeUpgradeIid(a_riid))
			NoteUpgradeRefused(core, a_riid, _ReturnAddress());
		return Detail::QueryInterface(core, static_cast<ID3D11Device*>(this), kIids, a_riid, a_out, _ReturnAddress());
	}

#define TW_CREATE_RESOURCE(Resource, Desc)                                                                                                       \
	HRESULT STDMETHODCALLTYPE DeviceHandle::Create##Resource(const Desc* a_desc, const D3D11_SUBRESOURCE_DATA* a_data, ID3D11##Resource** a_out) \
	{                                                                                                                                            \
		TW_SITE(Create##Resource);                                                                                                               \
		if (auto* const twSide = ForeignDraws::NativeDevice(twCaller)) {                                                                         \
			const HRESULT twResult = ForeignDraws::Adopted(twSide->Create##Resource(a_desc, a_data, a_out), a_out);                              \
			if (SUCCEEDED(twResult) && a_out && *a_out)                                                                                          \
				ForeignDraws::SideMemory::NotePlugin(ForeignDraws::JudgedCaller(twCaller), *a_out);                                              \
			return twResult;                                                                                                                     \
		}                                                                                                                                        \
		if (a_desc && a_out)                                                                                                                     \
			return Detail::Services().create##Resource(*a_desc, a_data, a_out);                                                                  \
		return Detail::Fail(core, twSite, a_out);                                                                                                \
	}

	TW_CREATE_RESOURCE(Buffer, D3D11_BUFFER_DESC)
	TW_CREATE_RESOURCE(Texture1D, D3D11_TEXTURE1D_DESC)
	TW_CREATE_RESOURCE(Texture2D, D3D11_TEXTURE2D_DESC)
	TW_CREATE_RESOURCE(Texture3D, D3D11_TEXTURE3D_DESC)

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateShaderResourceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
		ID3D11ShaderResourceView** a_out)
	{
		TW_SITE(CreateShaderResourceView);
		// It reads an engine texture through its mirror (ForeignDraws/EngineMirrors.h).
		if (ForeignDraws::NativeDevice(twCaller) && a_out && IsTexture2DWithoutGraph(a_resource)) {
			// No mirror can be made. The plugin gets the engine's own kind of view, which the game's materials can read.
			const auto desc = a_desc ? FullViewDesc(a_resource, *a_desc) : D3D11_SHADER_RESOURCE_VIEW_DESC{};
			bool exact = true;
			if (!TextureStreaming::ShellViewOf(a_resource, a_desc, a_out, exact))
				return MakeNativeView(a_resource, a_desc ? &desc : nullptr, a_out, "SRV", &::RenderGraph::Engine::Tripwire::CreateShaderResourceView);
			if (!*a_out)
				return E_INVALIDARG;
			if (!exact)
				PluginGaps::Note(twCaller, "ID3D11Device", "CreateShaderResourceView", "for some mips or another format of a streamed game texture, so it gets the whole one");
			return S_OK;
		}
		if (ForeignDraws::NativeDevice(twCaller))
			return ForeignDraws::Adopted(ForeignDraws::CreateSideShaderResourceView(a_resource, a_desc, a_out), a_out);
		if (IsHandle(a_resource))
			return MakeNativeView(a_resource, a_desc, a_out, "SRV", &::RenderGraph::Engine::Tripwire::CreateShaderResourceView);
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateUnorderedAccessView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC* a_desc,
		ID3D11UnorderedAccessView** a_out)
	{
		TW_SITE(CreateUnorderedAccessView);
		NoteEngineView(twCaller, "CreateUnorderedAccessView", a_resource);
		TW_FOREIGN_CREATE(CreateUnorderedAccessView(ForeignDraws::Plain(a_resource), a_desc, a_out));
		if (IsHandle(a_resource))
			return MakeNativeView(a_resource, a_desc, a_out, "UAV", &::RenderGraph::Engine::Tripwire::CreateUnorderedAccessView);
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateRenderTargetView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC* a_desc,
		ID3D11RenderTargetView** a_out)
	{
		TW_SITE(CreateRenderTargetView);
		NoteEngineView(twCaller, "CreateRenderTargetView", a_resource);
		TW_FOREIGN_CREATE(CreateRenderTargetView(ForeignDraws::Plain(a_resource), a_desc, a_out));
		if (IsHandle(a_resource))
			return MakeNativeView(a_resource, a_desc, a_out, "RTV", &::RenderGraph::Engine::Tripwire::CreateRenderTargetView);
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* a_desc,
		ID3D11DepthStencilView** a_out)
	{
		TW_SITE(CreateDepthStencilView);
		if (ForeignDraws::NativeDevice(twCaller))
			return ForeignDraws::Adopted(ForeignDraws::CreateSideDepthStencilView(a_resource, a_desc, a_out), a_out);
		if (IsHandle(a_resource))
			return MakeNativeView(a_resource, a_desc, a_out, "DSV", &::RenderGraph::Engine::Tripwire::CreateDepthStencilView);
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* a_elements, UINT a_count, const void* a_bytecode,
		SIZE_T a_length, ID3D11InputLayout** a_out)
	{
		TW_SITE(CreateInputLayout);
		TW_FOREIGN_CREATE(CreateInputLayout(a_elements, a_count, a_bytecode, a_length, a_out));
		if (a_out && (a_elements || !a_count)) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreateInputLayout(NativeOptions("InputLayout")).detach();
			return S_OK;
		}
		return Detail::Fail(core, twSite, a_out);
	}

#define TW_CREATE_SHADER(Shader)                                                                                                                 \
	HRESULT STDMETHODCALLTYPE DeviceHandle::Create##Shader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage*, ID3D11##Shader** a_out) \
	{                                                                                                                                            \
		TW_SITE(Create##Shader);                                                                                                                 \
		TW_FOREIGN_CREATE(Create##Shader(a_bytecode, a_length, nullptr, a_out));                                                                 \
		if (a_out && a_bytecode) {                                                                                                               \
			*a_out = ::RenderGraph::Engine::Tripwire::Create##Shader(NativeOptions(#Shader)).detach();                                           \
			return S_OK;                                                                                                                         \
		}                                                                                                                                        \
		return Detail::Fail(core, twSite, a_out);                                                                                                \
	}

	TW_CREATE_SHADER(VertexShader)
	TW_CREATE_SHADER(PixelShader)
	TW_CREATE_SHADER(ComputeShader)

	namespace
	{
		/**
		 * @brief Microsoft's effects framework (FX11) makes one per effect and passes it to each shader, also for shaders without interfaces. No
		 * shader gets it, the engine's or a plugin's, so dynamic linkage doesn't work (docs/development/mod-compatibility.md).
		 */
		class NullClassLinkage final : public ID3D11ClassLinkage
		{
		public:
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
			// Its users only name it (SetDebugObjectName). Nothing reads names back.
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
				NoteLinkage(_ReturnAddress(), "GetClassInstance");
				if (a_out)
					*a_out = nullptr;
				return E_NOTIMPL;
			}
			HRESULT STDMETHODCALLTYPE CreateClassInstance(LPCSTR, UINT, UINT, UINT, UINT, ID3D11ClassInstance** a_out) override
			{
				NoteLinkage(_ReturnAddress(), "CreateClassInstance");
				if (a_out)
					*a_out = nullptr;
				return E_NOTIMPL;
			}

		private:
			static void NoteLinkage(const void* a_caller, const char* a_method)
			{
				PluginGaps::Note(a_caller, "ID3D11ClassLinkage", a_method, "dynamic shader linkage is not supported, so it fails");
			}

			std::atomic<ULONG> references{ 1 };
			winrt::com_ptr<ID3D11Device> device{ nullptr };
		};
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateClassLinkage(ID3D11ClassLinkage** a_out)
	{
		TW_SITE(CreateClassLinkage);
		if (a_out) {
			*a_out = new NullClassLinkage(static_cast<ID3D11Device*>(this));
			return S_OK;
		}
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateBlendState(const D3D11_BLEND_DESC* a_desc, ID3D11BlendState** a_out)
	{
		TW_SITE(CreateBlendState);
		TW_FOREIGN_CREATE(CreateBlendState(a_desc, a_out));
		if (a_out && a_desc) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreateBlendState(NormalizedBlend(*a_desc), NativeOptions("BlendState")).detach();
			return S_OK;
		}
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* a_desc, ID3D11DepthStencilState** a_out)
	{
		TW_SITE(CreateDepthStencilState);
		TW_FOREIGN_CREATE(CreateDepthStencilState(a_desc, a_out));
		if (a_out && a_desc) {
			if (std::string error; !::RenderGraph::Engine::Pipeline::ValidDepthStencil(*a_desc, error))
				return RefuseState("depth stencil state", error, reinterpret_cast<void**>(a_out));
			*a_out = ::RenderGraph::Engine::Tripwire::CreateDepthStencilState(NormalizedDepthStencil(*a_desc), NativeOptions("DepthStencilState")).detach();
			return S_OK;
		}
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateRasterizerState(const D3D11_RASTERIZER_DESC* a_desc, ID3D11RasterizerState** a_out)
	{
		TW_SITE(CreateRasterizerState);
		TW_FOREIGN_CREATE(CreateRasterizerState(a_desc, a_out));
		if (a_out && a_desc) {
			if (std::string error; !::RenderGraph::Engine::Pipeline::ValidRasterizer(*a_desc, error))
				return RefuseState("rasterizer state", error, reinterpret_cast<void**>(a_out));
			*a_out = ::RenderGraph::Engine::Tripwire::CreateRasterizerState(*a_desc, NativeOptions("RasterizerState")).detach();
			return S_OK;
		}
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateSamplerState(const D3D11_SAMPLER_DESC* a_desc, ID3D11SamplerState** a_out)
	{
		TW_SITE(CreateSamplerState);
		D3D11_SAMPLER_DESC capped;
		if (a_desc) {
			capped = *a_desc;
			capped.MaxAnisotropy = (std::min)(capped.MaxAnisotropy, kMaxSamplerAnisotropy);
			a_desc = &capped;
		}
		TW_FOREIGN_CREATE(CreateSamplerState(a_desc, a_out));
		if (a_out && a_desc) {
			if (std::string error; !::RenderGraph::Engine::Pipeline::ValidSampler(*a_desc, error))
				return RefuseState("sampler state", error, reinterpret_cast<void**>(a_out));
			*a_out = ::RenderGraph::Engine::Tripwire::CreateSamplerState(NormalizedSampler(*a_desc), NativeOptions("SamplerState")).detach();
			return S_OK;
		}
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateQuery(const D3D11_QUERY_DESC* a_desc, ID3D11Query** a_out)
	{
		TW_SITE(CreateQuery);
		TW_FOREIGN_CREATE(CreateQuery(a_desc, a_out));
		if (a_out && a_desc) {
			*a_out = ::RenderGraph::Engine::Tripwire::CreateQuery(*a_desc, NativeOptions("Query")).detach();
			return S_OK;
		}
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CheckMultisampleQualityLevels(DXGI_FORMAT a_format, UINT a_sampleCount, UINT* a_levels)
	{
		TW_SITE(CheckMultisampleQualityLevels);
		TW_FOREIGN_DEVICE(CheckMultisampleQualityLevels(a_format, a_sampleCount, a_levels));
		return Detail::Fail(core, twSite, a_levels);
	}

	// What another plugin makes is made on its own device, so that device says what it can make.
	HRESULT STDMETHODCALLTYPE DeviceHandle::CheckFormatSupport(DXGI_FORMAT a_format, UINT* a_support)
	{
		TW_SITE(CheckFormatSupport);
		TW_FOREIGN_DEVICE(CheckFormatSupport(a_format, a_support));
		return Detail::Services().checkFormatSupport(a_format, a_support);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CheckFeatureSupport(D3D11_FEATURE a_feature, void* a_data, UINT a_size)
	{
		TW_SITE(CheckFeatureSupport);
		TW_FOREIGN_DEVICE(CheckFeatureSupport(a_feature, a_data, a_size));
		return Detail::Services().checkFeatureSupport(a_feature, a_data, a_size);
	}

	namespace
	{
		/** @brief Once per plugin, so that a crash inside DXVK on such a context has an explanation in the log. */
		void NoteDeferredContext(const void* a_caller)
		{
			static std::mutex lock;
			static auto* const logged = new std::unordered_set<std::string>;  // never destroyed: plugins may call during shutdown
			auto plugin = Util::CodeAddress::ModuleNameAt(a_caller);          // takes the loader's lock, so before this one
			{
				const std::scoped_lock guard(lock);
				if (!logged->insert(plugin).second)
					return;
			}
			logger::info("[ORG] foreign draws: {} records on a D3D11 deferred context of its own. It may use its own objects and the back buffer there; an engine object crashes it", plugin);
		}
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateDeferredContext(UINT a_flags, ID3D11DeviceContext** a_out)
	{
		TW_SITE(CreateDeferredContext);
		// Magelight UI records its pages this way on a thread of its own. On D3D12 its frame faults inside D3D11On12 with such lists, so there the
		// call fails and Magelight runs its pages in its frame. Nothing translates an engine handle on such a context.
		if (!::RenderGraph::Backend::IsD3D12())
			if (auto* const side = ForeignDraws::NativeDevice(twCaller)) {
				const HRESULT result = ForeignDraws::Adopted(side->CreateDeferredContext(a_flags, a_out), a_out);
				// Its command lists need adopting too, and an empty one gives their class.
				if (winrt::com_ptr<ID3D11CommandList> empty; SUCCEEDED(result) && a_out && *a_out && SUCCEEDED((*a_out)->FinishCommandList(FALSE, empty.put())))
					ForeignDraws::AdoptSideObject(empty.get());
				if (SUCCEEDED(result))
					NoteDeferredContext(twCaller);
				return result;
			}
		return Detail::Fail(core, twSite, a_out);
	}

	// The engine makes none of these.
#define TW_CREATE_PLUGIN_SHADER(Shader)                                                                                                          \
	HRESULT STDMETHODCALLTYPE DeviceHandle::Create##Shader(const void* a_bytecode, SIZE_T a_length, ID3D11ClassLinkage*, ID3D11##Shader** a_out) \
	{                                                                                                                                            \
		TW_SITE(Create##Shader);                                                                                                                 \
		TW_FOREIGN_CREATE(Create##Shader(a_bytecode, a_length, nullptr, a_out));                                                                 \
		return Detail::Fail(core, twSite, a_out);                                                                                                \
	}

	TW_CREATE_PLUGIN_SHADER(GeometryShader)
	TW_CREATE_PLUGIN_SHADER(HullShader)
	TW_CREATE_PLUGIN_SHADER(DomainShader)

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateGeometryShaderWithStreamOutput(const void* a_bytecode, SIZE_T a_length, const D3D11_SO_DECLARATION_ENTRY* a_entries, UINT a_entryCount,
		const UINT* a_strides, UINT a_strideCount, UINT a_stream, ID3D11ClassLinkage*, ID3D11GeometryShader** a_out)
	{
		TW_SITE(CreateGeometryShaderWithStreamOutput);
		TW_FOREIGN_CREATE(CreateGeometryShaderWithStreamOutput(a_bytecode, a_length, a_entries, a_entryCount, a_strides, a_strideCount, a_stream, nullptr, a_out));
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreatePredicate(const D3D11_QUERY_DESC* a_desc, ID3D11Predicate** a_out)
	{
		TW_SITE(CreatePredicate);
		TW_FOREIGN_CREATE(CreatePredicate(a_desc, a_out));
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CreateCounter(const D3D11_COUNTER_DESC* a_desc, ID3D11Counter** a_out)
	{
		TW_SITE(CreateCounter);
		TW_FOREIGN_CREATE(CreateCounter(a_desc, a_out));
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::OpenSharedResource(HANDLE a_handle, REFIID a_riid, void** a_out)
	{
		TW_SITE(OpenSharedResource);
		if (auto* const side = ForeignDraws::NativeDevice(twCaller)) {
			const HRESULT result = side->OpenSharedResource(a_handle, a_riid, a_out);
			if (winrt::com_ptr<ID3D11DeviceChild> child; SUCCEEDED(result) && a_out && *a_out && SUCCEEDED(static_cast<IUnknown*>(*a_out)->QueryInterface(IID_PPV_ARGS(child.put()))))
				ForeignDraws::AdoptSideObject(child.get());
			return result;
		}
		return Detail::Fail(core, twSite, a_out);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::CheckCounter(const D3D11_COUNTER_DESC* a_desc, D3D11_COUNTER_TYPE* a_type, UINT* a_active, LPSTR a_name,
		UINT* a_nameLength, LPSTR a_units, UINT* a_unitsLength, LPSTR a_description, UINT* a_descriptionLength)
	{
		TW_SITE(CheckCounter);
		TW_FOREIGN_DEVICE(CheckCounter(a_desc, a_type, a_active, a_name, a_nameLength, a_units, a_unitsLength, a_description, a_descriptionLength));
		core.Record(twSite.method, twCaller);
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
		TW_SITE(CheckCounterInfo);
		TW_FOREIGN_DEVICE(CheckCounterInfo(a_info));
		core.Record(twSite.method, twCaller);
		Detail::Zero(a_info);
	}

	HRESULT STDMETHODCALLTYPE DeviceHandle::SetExceptionMode(UINT a_flags)
	{
		TW_SITE(SetExceptionMode);
		TW_FOREIGN_DEVICE(SetExceptionMode(a_flags));
		return Detail::Fail(core, twSite);
	}

	UINT STDMETHODCALLTYPE DeviceHandle::GetExceptionMode()
	{
		TW_SITE(GetExceptionMode);
		TW_FOREIGN_DEVICE(GetExceptionMode());
		core.Record(twSite.method, twCaller);
		return 0;
	}

#undef TW_FOREIGN_CREATE
#undef TW_FOREIGN_DEVICE

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetDevice(REFIID a_riid, void** a_out)
	{
		// Overlays take the device to draw with from the swap chain they present on.
		return EngineDevice()->QueryInterface(a_riid, a_out);
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetDesc(DXGI_SWAP_CHAIN_DESC* a_out)
	{
		// After a resize the native swap chain has the current size and format.
		return a_out ? Detail::Services().getDesc(a_out) : E_INVALIDARG;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::Present(UINT a_syncInterval, UINT a_flags)
	{
		if (Native::PluginPresents::Running())
			return Native::PluginPresents::Answer();
		Native::PluginPresents::NotePresent();
		return Detail::Services().present(a_syncInterval, a_flags);
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetBuffer(UINT a_buffer, REFIID a_riid, void** a_out)
	{
		const HRESULT overlay = ForeignDraws::NativeBackBuffer(_ReturnAddress(), a_riid, a_out);
		return overlay != E_NOINTERFACE ? overlay : Detail::Services().getBuffer(a_buffer, a_riid, a_out);
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::ResizeBuffers(UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags)
	{
		// The render thread draws beside the plugins' Present hooks, and the swap chain follows the window by itself.
		if (Native::PluginPresents::Running()) {
			DXGI_SWAP_CHAIN_DESC current{};
			if (SUCCEEDED(Detail::Services().getDesc(&current)) &&
				((!a_width && !a_height) || (a_width == current.BufferDesc.Width && a_height == current.BufferDesc.Height)))
				return S_OK;
			PluginGaps::Note(_ReturnAddress(), "IDXGISwapChain", "ResizeBuffers", "from a Present hook, where the swap chain keeps the window's size");
			return DXGI_ERROR_INVALID_CALL;
		}
		return Detail::Services().resizeBuffers(a_count, a_width, a_height, a_format, a_flags);
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetFullscreenState(BOOL* a_fullscreen, IDXGIOutput** a_target)
	{
		// Native presents to a borderless window only.
		Detail::Zero(a_fullscreen);
		Detail::Zero(a_target);
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::SetFullscreenState(BOOL a_fullscreen, IDXGIOutput*)
	{
		static std::atomic_flag logged;
		if (a_fullscreen && !logged.test_and_set())
			logger::info("[ORG native] the engine asked for exclusive fullscreen; CS stays in the borderless window");
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetContainingOutput(IDXGIOutput** a_out) { return Detail::Services().getContainingOutput(a_out); }

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetParent(REFIID a_riid, void** a_out)
	{
		// An overlay takes the factory from here, for its own window's swap chain or to look at the adapters.
		return Detail::Services().getFactory(a_riid, a_out);
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetLastPresentCount(UINT* a_out)
	{
		if (!a_out)
			return E_POINTER;
		*a_out = Detail::Services().lastPresentCount();
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE SwapChainHandle::GetFrameStatistics(DXGI_FRAME_STATISTICS* a_out)
	{
		// Vulkan has no such counts, and D3D12's real swap chain can't be asked while a present runs. So this answers as DXGI does for a window
		// that isn't presented by flips. DISJOINT would tell the caller to try again.
		Detail::Zero(a_out);
		PluginGaps::Note(_ReturnAddress(), "IDXGISwapChain", "GetFrameStatistics", "the refresh counts are not known, so it fails as for a window without flips");
		return DXGI_ERROR_INVALID_CALL;
	}
}
