// The tripwire handles' self-test. It needs no device, so it runs in the plugin at startup with CS_ORG_TRIPWIRE_SELFTEST=1
// (cmake/XSEPlugin.cmake adds this file to the plugin). Logs "[ORG] tripwire self-test: PASS", or each failed check and "FAIL".
#include "EnginePorts/Tripwire/Tripwire.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "RenderGraph/Native/Native.h"
#include "Utils/Switches.h"
#include "Utils/D3D.h"

#include <d3d11_1.h>

#include <cstring>
#include <thread>

namespace RenderGraph::Engine::Tripwire::SelfTest
{
	namespace
	{
		struct Checks
		{
			std::uint32_t total = 0;
			std::uint32_t failed = 0;

			void operator()(bool a_ok, std::string_view a_what)
			{
				++total;
				if (a_ok)
					return;
				++failed;
				logger::error("[ORG] tripwire self-test: FAIL {}", a_what);
			}
		};

		template <class T>
		bool SameBytes(const T& a_left, const T& a_right)
		{
			return std::memcmp(&a_left, &a_right, sizeof(T)) == 0;
		}

		// A forbidden call must fail, zero its outputs, and be counted once.
		template <class F>
		void CheckTrip(Checks& a_check, Kind a_kind, const char* a_method, F&& a_call)
		{
			const auto label = fmt::format("{}::{}", InterfaceName(a_kind), a_method);
			const auto before = Detail::Calls(a_kind, a_method);
			a_check(a_call(), label + " fails and zeroes its outputs");
			a_check(Detail::Calls(a_kind, a_method) == before + 1, label + " is recorded");
		}

		template <class I>
		void CheckCommon(Checks& a_check, I* a_object, Kind a_kind, std::string_view a_name)
		{
			const std::string interfaceName = InterfaceName(a_kind);
			a_check(a_object != nullptr, interfaceName + " is made");
			if (!a_object)
				return;
			a_check(IsHandle(a_object), interfaceName + " is recognised as a handle");
			const auto info = Describe(a_object);
			a_check(info.kind == a_kind && info.name == a_name, interfaceName + " describes its kind and name");

			a_check(a_object->AddRef() == 2, interfaceName + " AddRef counts");
			a_check(a_object->Release() == 1, interfaceName + " Release counts");

			void* out = nullptr;
			a_check(a_object->QueryInterface(__uuidof(I), &out) == S_OK && out == a_object, interfaceName + " answers its own IID");
			if (out)
				static_cast<I*>(out)->Release();
			out = nullptr;
			a_check(a_object->QueryInterface(__uuidof(IUnknown), &out) == S_OK && out == static_cast<IUnknown*>(a_object), interfaceName + " answers IUnknown");
			if (out)
				static_cast<IUnknown*>(out)->Release();
			out = reinterpret_cast<void*>(1);
			const IID foreign = a_kind == Kind::Device ? __uuidof(ID3D11DeviceContext) : __uuidof(ID3D11Device);
			CheckTrip(a_check, a_kind, "QueryInterface", [&] { return a_object->QueryInterface(foreign, &out) == E_NOINTERFACE && out == nullptr; });
			a_check(a_object->AddRef() == 2 && a_object->Release() == 1, interfaceName + " QueryInterface leaves the count balanced");

			constexpr std::string_view renamed = "Tripwire::SelfTest renamed";
			a_check(a_object->SetPrivateData(Util::WKPDID_D3DDebugObjectNameT, static_cast<UINT>(renamed.size()), renamed.data()) == S_OK,
				interfaceName + " takes a debug name");
			char buffer[64]{};
			UINT size = sizeof(buffer);
			a_check(a_object->GetPrivateData(Util::WKPDID_D3DDebugObjectNameT, &size, buffer) == S_OK && std::string_view(buffer, size) == renamed,
				interfaceName + " returns its debug name");
			const std::uint32_t value = 7;
			CheckTrip(a_check, a_kind, "SetPrivateData",
				[&] { return a_object->SetPrivateData(__uuidof(ID3D11Texture2D), sizeof(value), &value) == E_FAIL; });
		}

		template <class I>
		void CheckGetDevice(Checks& a_check, I* a_object, Kind a_kind)
		{
			CheckTrip(a_check, a_kind, "GetDevice", [&] {
				auto* device = reinterpret_cast<ID3D11Device*>(1);
				a_object->GetDevice(&device);
				return device == nullptr;
			});
		}

		template <class I>
		void CheckFinalRelease(Checks& a_check, winrt::com_ptr<I>& a_object, Kind a_kind)
		{
			a_check(a_object.detach()->Release() == 0, std::string(InterfaceName(a_kind)) + " last Release reaches 0");
		}

		void Resources(Checks& a_check)
		{
			D3D11_TEXTURE1D_DESC desc1{ 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
			auto texture1 = CreateTexture1D(desc1, { .name = "SelfTest::Texture1D" });
			CheckCommon(a_check, texture1.get(), Kind::Texture1D, "SelfTest::Texture1D");
			D3D11_TEXTURE1D_DESC read1{};
			texture1->GetDesc(&read1);
			a_check(SameBytes(read1, desc1), "ID3D11Texture1D GetDesc returns its description");
			CheckGetDevice(a_check, texture1.get(), Kind::Texture1D);
			CheckFinalRelease(a_check, texture1, Kind::Texture1D);

			D3D11_TEXTURE2D_DESC desc2{ 128, 64, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT,
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0 };
			auto texture2 = CreateTexture2D(desc2, { .name = "SelfTest::Texture2D" });
			CheckCommon(a_check, texture2.get(), Kind::Texture2D, "SelfTest::Texture2D");
			D3D11_TEXTURE2D_DESC read2{};
			texture2->GetDesc(&read2);
			a_check(SameBytes(read2, desc2), "ID3D11Texture2D GetDesc returns its description");
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			texture2->GetType(&dimension);
			a_check(dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D, "ID3D11Texture2D GetType answers TEXTURE2D");
			CheckGetDevice(a_check, texture2.get(), Kind::Texture2D);
			CheckTrip(a_check, Kind::Texture2D, "GetEvictionPriority", [&] { return texture2->GetEvictionPriority() == 0; });

			D3D11_TEXTURE3D_DESC desc3{ 32, 32, 8, 1, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
			auto texture3 = CreateTexture3D(desc3, { .name = "SelfTest::Texture3D" });
			CheckCommon(a_check, texture3.get(), Kind::Texture3D, "SelfTest::Texture3D");
			D3D11_TEXTURE3D_DESC read3{};
			texture3->GetDesc(&read3);
			a_check(SameBytes(read3, desc3), "ID3D11Texture3D GetDesc returns its description");
			CheckGetDevice(a_check, texture3.get(), Kind::Texture3D);

			D3D11_BUFFER_DESC bufferDesc{ 256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
			auto buffer = CreateBuffer(bufferDesc, { .name = "SelfTest::Buffer" });
			CheckCommon(a_check, buffer.get(), Kind::Buffer, "SelfTest::Buffer");
			D3D11_BUFFER_DESC readBuffer{};
			buffer->GetDesc(&readBuffer);
			a_check(SameBytes(readBuffer, bufferDesc), "ID3D11Buffer GetDesc returns its description");
			CheckGetDevice(a_check, buffer.get(), Kind::Buffer);
			CheckFinalRelease(a_check, buffer, Kind::Buffer);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = desc2.Format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D = { 0, 1 };
			auto srv = CreateShaderResourceView(texture2.get(), srvDesc, { .name = "SelfTest::SRV" });
			CheckCommon(a_check, srv.get(), Kind::ShaderResourceView, "SelfTest::SRV");
			D3D11_SHADER_RESOURCE_VIEW_DESC readSrv{};
			srv->GetDesc(&readSrv);
			a_check(SameBytes(readSrv, srvDesc), "ID3D11ShaderResourceView GetDesc returns its description");
			ID3D11Resource* viewed = nullptr;
			srv->GetResource(&viewed);
			a_check(viewed == texture2.get(), "ID3D11ShaderResourceView GetResource returns its texture");
			if (viewed)
				viewed->Release();
			CheckGetDevice(a_check, srv.get(), Kind::ShaderResourceView);

			D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
			rtvDesc.Format = desc2.Format;
			rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			auto rtv = CreateRenderTargetView(texture2.get(), rtvDesc, { .name = "SelfTest::RTV" });
			CheckCommon(a_check, rtv.get(), Kind::RenderTargetView, "SelfTest::RTV");
			D3D11_RENDER_TARGET_VIEW_DESC readRtv{};
			rtv->GetDesc(&readRtv);
			a_check(SameBytes(readRtv, rtvDesc), "ID3D11RenderTargetView GetDesc returns its description");

			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
			dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
			dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			auto dsv = CreateDepthStencilView(nullptr, dsvDesc, { .name = "SelfTest::DSV" });
			CheckCommon(a_check, dsv.get(), Kind::DepthStencilView, "SelfTest::DSV");
			D3D11_DEPTH_STENCIL_VIEW_DESC readDsv{};
			dsv->GetDesc(&readDsv);
			a_check(SameBytes(readDsv, dsvDesc), "ID3D11DepthStencilView GetDesc returns its description");
			CheckTrip(a_check, Kind::DepthStencilView, "GetResource", [&] {
				auto* resource = reinterpret_cast<ID3D11Resource*>(1);
				dsv->GetResource(&resource);
				return resource == nullptr;
			});

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = desc3.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
			uavDesc.Texture3D = { 0, 0, 8 };
			auto uav = CreateUnorderedAccessView(texture3.get(), uavDesc, { .name = "SelfTest::UAV" });
			CheckCommon(a_check, uav.get(), Kind::UnorderedAccessView, "SelfTest::UAV");
			D3D11_UNORDERED_ACCESS_VIEW_DESC readUav{};
			uav->GetDesc(&readUav);
			a_check(SameBytes(readUav, uavDesc), "ID3D11UnorderedAccessView GetDesc returns its description");

			// The views hold their resources, so the textures outlive the caller's references.
			CheckFinalRelease(a_check, srv, Kind::ShaderResourceView);
			CheckFinalRelease(a_check, rtv, Kind::RenderTargetView);
			a_check(texture2.detach()->Release() == 0, "ID3D11Texture2D is freed after its views");
			texture3->AddRef();
			a_check(texture3->Release() == 2, "ID3D11UnorderedAccessView holds its texture");
			CheckFinalRelease(a_check, uav, Kind::UnorderedAccessView);
			CheckFinalRelease(a_check, texture3, Kind::Texture3D);
			CheckFinalRelease(a_check, dsv, Kind::DepthStencilView);
		}

		void ShadersAndStates(Checks& a_check)
		{
			auto vs = CreateVertexShader({ .name = "SelfTest::VS" });
			CheckCommon(a_check, vs.get(), Kind::VertexShader, "SelfTest::VS");
			CheckGetDevice(a_check, vs.get(), Kind::VertexShader);
			auto ps = CreatePixelShader({ .name = "SelfTest::PS" });
			CheckCommon(a_check, ps.get(), Kind::PixelShader, "SelfTest::PS");
			auto cs = CreateComputeShader({ .name = "SelfTest::CS" });
			CheckCommon(a_check, cs.get(), Kind::ComputeShader, "SelfTest::CS");

			winrt::com_ptr<ID3D11InputLayout> layout;
			{
				std::string position = "POSITION", texcoord = "TEXCOORD";
				const D3D11_INPUT_ELEMENT_DESC elements[] = {
					{ position.c_str(), 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
					{ texcoord.c_str(), 0, DXGI_FORMAT_R16G16_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
				};
				layout = CreateInputLayout(elements, { .name = "SelfTest::InputLayout" });
				position.assign("XXXXXXXX");
				texcoord.assign("XXXXXXXX");
			}
			CheckCommon(a_check, layout.get(), Kind::InputLayout, "SelfTest::InputLayout");
			const auto elements = InputElements(layout.get());
			a_check(elements.size() == 2 && std::string_view(elements[0].SemanticName) == "POSITION" && std::string_view(elements[1].SemanticName) == "TEXCOORD" &&
						elements[1].AlignedByteOffset == 12,
				"ID3D11InputLayout keeps its elements and semantic names");
			a_check(InputElements(vs.get()).empty(), "InputElements refuses handles of another kind");

			const CD3D11_BLEND_DESC blendDesc{ CD3D11_DEFAULT{} };
			auto blend = CreateBlendState(blendDesc, { .name = "SelfTest::Blend" });
			CheckCommon(a_check, blend.get(), Kind::BlendState, "SelfTest::Blend");
			D3D11_BLEND_DESC readBlend{};
			blend->GetDesc(&readBlend);
			a_check(SameBytes(readBlend, static_cast<const D3D11_BLEND_DESC&>(blendDesc)), "ID3D11BlendState GetDesc returns its description");

			const CD3D11_DEPTH_STENCIL_DESC depthDesc{ CD3D11_DEFAULT{} };
			auto depth = CreateDepthStencilState(depthDesc, { .name = "SelfTest::DepthStencil" });
			CheckCommon(a_check, depth.get(), Kind::DepthStencilState, "SelfTest::DepthStencil");
			D3D11_DEPTH_STENCIL_DESC readDepth{};
			depth->GetDesc(&readDepth);
			a_check(SameBytes(readDepth, static_cast<const D3D11_DEPTH_STENCIL_DESC&>(depthDesc)), "ID3D11DepthStencilState GetDesc returns its description");

			const CD3D11_RASTERIZER_DESC rasterDesc{ CD3D11_DEFAULT{} };
			auto raster = CreateRasterizerState(rasterDesc, { .name = "SelfTest::Rasterizer" });
			CheckCommon(a_check, raster.get(), Kind::RasterizerState, "SelfTest::Rasterizer");
			D3D11_RASTERIZER_DESC readRaster{};
			raster->GetDesc(&readRaster);
			a_check(SameBytes(readRaster, static_cast<const D3D11_RASTERIZER_DESC&>(rasterDesc)), "ID3D11RasterizerState GetDesc returns its description");

			const CD3D11_SAMPLER_DESC samplerDesc{ CD3D11_DEFAULT{} };
			auto sampler = CreateSamplerState(samplerDesc, { .name = "SelfTest::Sampler" });
			CheckCommon(a_check, sampler.get(), Kind::SamplerState, "SelfTest::Sampler");
			D3D11_SAMPLER_DESC readSampler{};
			sampler->GetDesc(&readSampler);
			a_check(SameBytes(readSampler, static_cast<const D3D11_SAMPLER_DESC&>(samplerDesc)), "ID3D11SamplerState GetDesc returns its description");
			CheckGetDevice(a_check, sampler.get(), Kind::SamplerState);

			const D3D11_QUERY_DESC queryDesc{ D3D11_QUERY_EVENT, 0 };
			auto query = CreateQuery(queryDesc, { .name = "SelfTest::Query" });
			CheckCommon(a_check, query.get(), Kind::Query, "SelfTest::Query");
			D3D11_QUERY_DESC readQuery{};
			query->GetDesc(&readQuery);
			a_check(SameBytes(readQuery, queryDesc), "ID3D11Query GetDesc returns its description");
			CheckTrip(a_check, Kind::Query, "GetDataSize", [&] { return query->GetDataSize() == 0; });
		}

		void DeviceObjects(Checks& a_check)
		{
			auto device = CreateDevice({ .name = "SelfTest::Device" });
			CheckCommon(a_check, device.get(), Kind::Device, "SelfTest::Device");
			CheckTrip(a_check, Kind::Device, "CreateBuffer", [&] {
				const D3D11_BUFFER_DESC desc{ 16, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
				auto* buffer = reinterpret_cast<ID3D11Buffer*>(1);
				return device->CreateBuffer(&desc, nullptr, &buffer) == E_FAIL && buffer == nullptr;
			});
			CheckTrip(a_check, Kind::Device, "GetImmediateContext", [&] {
				auto* context = reinterpret_cast<ID3D11DeviceContext*>(1);
				device->GetImmediateContext(&context);
				return context == nullptr;
			});
			CheckTrip(a_check, Kind::Device, "GetFeatureLevel", [&] { return device->GetFeatureLevel() == D3D_FEATURE_LEVEL{}; });

			auto context = CreateDeviceContext({ .name = "SelfTest::Context" });
			CheckCommon(a_check, context.get(), Kind::DeviceContext, "SelfTest::Context");
			CheckGetDevice(a_check, context.get(), Kind::DeviceContext);
			auto texture = CreateTexture2D({ 4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0 },
				{ .name = "SelfTest::Mapped" });
			CheckTrip(a_check, Kind::DeviceContext, "Map", [&] {
				D3D11_MAPPED_SUBRESOURCE mapped;
				std::memset(&mapped, 0xCD, sizeof(mapped));
				return context->Map(texture.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped) == E_FAIL && mapped.pData == nullptr && mapped.RowPitch == 0;
			});
			CheckTrip(a_check, Kind::DeviceContext, "Draw", [&] {
				context->Draw(3, 0);
				return true;
			});
			// A getter answers the kept binds, none yet: the array is zeroed for the count passed in, then the count.
			{
				const auto before = Detail::Calls(Kind::DeviceContext, "RSGetViewports");
				D3D11_VIEWPORT viewports[2];
				std::memset(viewports, 0xCD, sizeof(viewports));
				UINT count = 2;
				context->RSGetViewports(&count, viewports);
				a_check(count == 0 && viewports[0].Width == 0.0f && viewports[1].Width == 0.0f, "ID3D11DeviceContext::RSGetViewports answers no viewport");
				a_check(Detail::Calls(Kind::DeviceContext, "RSGetViewports") == before, "a context getter is no tripwire");
				const D3D11_VIEWPORT set{ 0.0f, 0.0f, 64.0f, 32.0f, 0.0f, 1.0f };
				context->RSSetViewports(1, &set);
				count = 2;
				context->RSGetViewports(&count, viewports);
				a_check(count == 1 && viewports[0].Width == 64.0f && viewports[1].Width == 0.0f, "a context keeps the viewport it was given");
				context->ClearState();
				count = 2;
				context->RSGetViewports(&count, viewports);
				a_check(count == 0, "ClearState drops the kept binds");
			}
			CheckTrip(a_check, Kind::DeviceContext, "GetData", [&] {
				std::uint32_t data = 0xCDCDCDCD;
				return context->GetData(nullptr, &data, sizeof(data), 0) == E_FAIL && data == 0;
			});

			DXGI_SWAP_CHAIN_DESC swapDesc{};
			swapDesc.BufferDesc = { 1920, 1080, { 60, 1 }, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED };
			swapDesc.SampleDesc = { 1, 0 };
			swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			swapDesc.BufferCount = 2;
			swapDesc.Windowed = TRUE;
			swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			auto swapChain = CreateSwapChain(swapDesc, { .name = "SelfTest::SwapChain" });
			CheckCommon(a_check, swapChain.get(), Kind::SwapChain, "SelfTest::SwapChain");
			DXGI_SWAP_CHAIN_DESC readSwap{};
			a_check(swapChain->GetDesc(&readSwap) == S_OK && SameBytes(readSwap, swapDesc), "IDXGISwapChain GetDesc returns its description");
			CheckTrip(a_check, Kind::SwapChain, "Present", [&] { return swapChain->Present(1, 0) == E_FAIL; });
			CheckTrip(a_check, Kind::SwapChain, "GetBuffer", [&] {
				void* surface = reinterpret_cast<void*>(1);
				return swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), &surface) == E_FAIL && surface == nullptr;
			});
			CheckFinalRelease(a_check, swapChain, Kind::SwapChain);

			// An overlay's hook: the object's vtable pointer leads to the overlay's own copy. Kept handles are never freed.
			auto hooked = CreateSwapChain(swapDesc, { .name = "SelfTest::HookedSwapChain" });
			KeepEngineObject(hooked.get());
			auto& table = *reinterpret_cast<void***>(hooked.get());
			std::vector<void*> copy(table, table + 18);
			void** const own = std::exchange(table, copy.data());
			a_check(IsHandle(hooked.get()) && Describe(hooked.get()).name == "SelfTest::HookedSwapChain", "a kept handle is recognised with a copied vtable");
			table = own;
			CheckFinalRelease(a_check, context, Kind::DeviceContext);
			CheckFinalRelease(a_check, device, Kind::Device);
		}

		/** @brief A minimal D3D11 object that is no handle, standing in for a DXVK object: no device exists this early. */
		template <class I>
		class FakeChild : public I
		{
		public:
			virtual ~FakeChild() = default;

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_riid == __uuidof(IUnknown) || a_riid == __uuidof(ID3D11DeviceChild) || a_riid == __uuidof(I)) {
					AddRef();
					*a_out = static_cast<I*>(this);
					return S_OK;
				}
				*a_out = nullptr;
				return E_NOINTERFACE;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = --refs;
				if (left == 0)
					delete this;
				return left;
			}
			void STDMETHODCALLTYPE GetDevice(ID3D11Device** a_out) override { Detail::Zero(a_out); }
			HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a_guid, UINT* a_size, void* a_data) override
			{
				if (!a_size || a_guid != guid || !stored)
					return DXGI_ERROR_NOT_FOUND;
				if (*a_size < sizeof(IUnknown*))
					return DXGI_ERROR_MORE_DATA;
				stored.copy_to(static_cast<IUnknown**>(a_data));
				*a_size = sizeof(IUnknown*);
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a_guid, UINT a_size, const void* a_data) override
			{
				if (a_guid != Util::WKPDID_D3DDebugObjectNameT || !a_data)
					return E_NOTIMPL;
				name.assign(static_cast<const char*>(a_data), a_size);
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a_guid, const IUnknown* a_data) override
			{
				guid = a_guid;
				stored.copy_from(const_cast<IUnknown*>(a_data));
				return S_OK;
			}

			std::string name;

		private:
			std::atomic<ULONG> refs{ 1 };
			GUID guid{};
			winrt::com_ptr<IUnknown> stored;
		};

		class FakeTexture final : public FakeChild<ID3D11Texture2D>
		{
		public:
			explicit FakeTexture(const D3D11_TEXTURE2D_DESC& a_desc) :
				desc(a_desc) {}
			void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION* a_out) override { *a_out = D3D11_RESOURCE_DIMENSION_TEXTURE2D; }
			void STDMETHODCALLTYPE SetEvictionPriority(UINT a_priority) override { priority = a_priority; }
			UINT STDMETHODCALLTYPE GetEvictionPriority() override { return priority; }
			void STDMETHODCALLTYPE GetDesc(D3D11_TEXTURE2D_DESC* a_out) override { *a_out = desc; }

		private:
			D3D11_TEXTURE2D_DESC desc;
			UINT priority = 0;
		};

		class FakeView final : public FakeChild<ID3D11ShaderResourceView>
		{
		public:
			explicit FakeView(const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc) :
				desc(a_desc) {}
			void STDMETHODCALLTYPE GetResource(ID3D11Resource** a_out) override { Detail::Zero(a_out); }
			void STDMETHODCALLTYPE GetDesc(D3D11_SHADER_RESOURCE_VIEW_DESC* a_out) override { *a_out = desc; }

		private:
			D3D11_SHADER_RESOURCE_VIEW_DESC desc;
		};

		template <class Fake, class Desc>
		winrt::com_ptr<Fake> MakeFake(const Desc& a_desc)
		{
			winrt::com_ptr<Fake> fake;
			fake.attach(new Fake(a_desc));
			return fake;
		}

		void Guest(Checks& a_check)
		{
			const D3D11_TEXTURE2D_DESC desc{ 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
			auto inner = MakeFake<FakeTexture>(desc);
			auto outer = CreateTexture2D(desc, { .name = "SelfTest::Outer" }, inner.get());
			a_check(Describe(outer.get()).wrapped == inner.get(), "a guest handle holds the object it wraps");
			a_check(Unwrap(outer.get()) == inner.get(), "Unwrap returns the wrapped object");
			auto notAnObject = desc;
			auto* plain = reinterpret_cast<ID3D11Texture2D*>(&notAnObject);
			a_check(!IsHandle(plain) && Unwrap(plain) == plain, "Unwrap leaves other objects alone");

			const auto setBefore = Detail::Calls(Kind::Texture2D, "SetEvictionPriority");
			outer->SetEvictionPriority(5);
			a_check(Detail::Calls(Kind::Texture2D, "SetEvictionPriority") == setBefore + 1, "a forwarded call is not recorded");
			a_check(inner->GetEvictionPriority() == 5, "a forwarded call reaches the wrapped object");

			constexpr std::string_view name = "SelfTest::Renamed";
			outer->SetPrivateData(Util::WKPDID_D3DDebugObjectNameT, static_cast<UINT>(name.size()), name.data());
			a_check(inner->name == name, "a guest handle's debug name reaches the wrapped object");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = desc.Format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D = { 0, 1 };
			auto innerSrv = MakeFake<FakeView>(srvDesc);
			auto outerSrv = CreateShaderResourceView(outer.get(), srvDesc, { .name = "SelfTest::OuterSRV" }, innerSrv.get());
			ID3D11ShaderResourceView* const views[] = { outerSrv.get(), nullptr };
			a_check(Unwrap(outerSrv.get()) == innerSrv.get(), "a view handle unwraps to the view it wraps");

			auto innerContext = CreateDeviceContext({ .name = "SelfTest::InnerContext" });
			auto outerContext = CreateDeviceContext({ .name = "SelfTest::OuterContext" }, innerContext.get());
			// A bind stays in the guest context and reaches nothing below it.
			const auto bindBefore = Detail::Calls(Kind::DeviceContext, "PSSetShaderResources");
			outerContext->PSSetShaderResources(0, 2, views);
			a_check(Detail::Calls(Kind::DeviceContext, "PSSetShaderResources") == bindBefore, "a guest context keeps a bind and forwards nothing");
			{
				ID3D11ShaderResourceView* read[2] = { nullptr, reinterpret_cast<ID3D11ShaderResourceView*>(1) };
				outerContext->PSGetShaderResources(0, 2, read);
				a_check(read[0] == outerSrv.get() && read[1] == nullptr, "a guest context answers the views it was given, handles as they were");
				if (read[0])
					read[0]->Release();
			}
			// A draw trips at the guest context, and the inner one never sees it.
			const auto drawBefore = Detail::Calls(Kind::DeviceContext, "Draw");
			outerContext->Draw(3, 0);
			a_check(Detail::Calls(Kind::DeviceContext, "Draw") == drawBefore + 1, "a guest context drops a draw and records it once");
			// Work outside draws goes on: the inner native context fails it, and the guest returns that.
			D3D11_MAPPED_SUBRESOURCE mapped{};
			a_check(outerContext->Map(outer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped) == E_FAIL, "a guest context returns the wrapped context's result");
			{
				void* upgraded = reinterpret_cast<void*>(1);
				a_check(outerContext->QueryInterface(__uuidof(ID3D11DeviceContext1), &upgraded) == E_NOINTERFACE && upgraded == nullptr,
					"a guest context refuses a later context interface");
			}

			void* out = reinterpret_cast<void*>(1);
			const auto queryBefore = Detail::Calls(Kind::Texture2D, "QueryInterface");
			auto native = CreateTexture2D(desc, { .name = "SelfTest::Native" });
			a_check(native->QueryInterface(__uuidof(ID3D11Texture3D), &out) == E_NOINTERFACE && out == nullptr, "another texture interface is refused");
			a_check(Detail::Calls(Kind::Texture2D, "QueryInterface") == queryBefore, "refusing another D3D11 object interface is no tripwire");
		}

		// An engine field's handle can wrap another handle, which D3D11 must never be given.
		void Nested(Checks& a_check)
		{
			const D3D11_TEXTURE2D_DESC desc{ 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
			auto real = MakeFake<FakeTexture>(desc);
			auto middle = CreateTexture2D(desc, { .name = "SelfTest::NestedMiddle" }, real.get());
			auto field = CreateTexture2D(desc, { .name = "SelfTest::NestedField" }, middle.get());
			a_check(Describe(field.get()).wrapped == middle.get(), "a handle holds the handle it wraps");
			a_check(Unwrap(field.get()) == real.get(), "Unwrap goes through a wrapped handle to the object below it");
			a_check(WrappedObject(field.get()) == static_cast<IUnknown*>(real.get()), "WrappedObject goes through a wrapped handle to the object below it");

			auto native = CreateTexture2D(desc, { .name = "SelfTest::NestedNative" });
			auto nativeField = CreateTexture2D(desc, { .name = "SelfTest::NestedNativeField" }, native.get());
			a_check(WrappedObject(nativeField.get()) == nullptr, "WrappedObject answers null when no object lies below the handles");
			auto* const expected = Native::Active() ? native.get() : nullptr;
			a_check(Unwrap(nativeField.get()) == expected, "Unwrap answers the innermost handle in native mode, null otherwise, when no object lies below it");
		}

		/** @brief The count a COM object has, read with one AddRef and Release. */
		ULONG RefsOf(IUnknown* a_object)
		{
			a_object->AddRef();
			return a_object->Release();
		}

		void Retargets(Checks& a_check)
		{
			(void)TakeRetired();
			const D3D11_TEXTURE2D_DESC firstDesc{ 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
			auto secondDesc = firstDesc;
			secondDesc.Width = 32;
			secondDesc.Height = 24;
			auto first = MakeFake<FakeTexture>(firstDesc);
			auto second = MakeFake<FakeTexture>(secondDesc);
			auto firstOwner = std::make_shared<int>(1);
			auto secondOwner = std::make_shared<int>(2);
			std::weak_ptr<int> firstWatched = firstOwner;
			auto field = CreateTexture2D(firstDesc, { .name = "SelfTest::RetargetField", .owner = std::move(firstOwner) }, first.get());

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = firstDesc.Format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D = { 0, 1 };
			auto firstSrv = MakeFake<FakeView>(srvDesc);
			auto secondSrv = MakeFake<FakeView>(srvDesc);
			auto fieldSrv = CreateShaderResourceView(field.get(), srvDesc, { .name = "SelfTest::RetargetFieldSRV" }, firstSrv.get());

			a_check(Unwrap(fieldSrv.get()) == firstSrv.get(), "a bound view unwraps to the first object before a retarget");
			const ULONG firstRefs = RefsOf(first.get());

			Retarget(field.get(), { .wrap = second.get(), .desc = secondDesc, .owner = std::move(secondOwner) });
			Retarget(fieldSrv.get(), { .wrap = secondSrv.get(), .desc = srvDesc });

			a_check(Unwrap(field.get()) == second.get(), "a retargeted texture unwraps to the second object");
			D3D11_TEXTURE2D_DESC read{};
			field->GetDesc(&read);
			a_check(SameBytes(read, secondDesc), "a retargeted texture answers GetDesc with the second description");
			const auto owner = OwnerOf(field.get());
			a_check(owner && *std::static_pointer_cast<const int>(owner) == 2, "a retargeted handle keeps the second owner");
			a_check(GraphResourceOf(field.get()) == nullptr, "a retargeted handle answers GraphResourceOf from its target");
			a_check(Unwrap(fieldSrv.get()) == secondSrv.get(), "the same bound view unwraps to the second object after a retarget");
			winrt::com_ptr<ID3D11Resource> viewResource;
			fieldSrv->GetResource(viewResource.put());
			a_check(viewResource.get() == static_cast<ID3D11Resource*>(field.get()), "a retargeted view still answers GetResource with the field's texture");

			a_check(RefsOf(first.get()) == firstRefs && !firstWatched.expired(), "the first object and owner live until ServiceRetired");
			auto retired = TakeRetired();
			a_check(retired.size() == 3, "a retarget queues the old objects and the old owner");
			retired.clear();
			a_check(RefsOf(first.get()) == firstRefs - 1, "the handle's reference to the first object is released once taken from the queue");
			a_check(!firstWatched.expired(), "the first object keeps its owner, since it can outlive the handle");

			auto unbacked = CreateUnbackedTexture2D(firstDesc, { .name = "SelfTest::Unbacked" });
			a_check(IsUnbacked(unbacked.get()) && !IsUnbacked(field.get()), "an unbacked handle is told from a backed one");
			auto unbackedSrv = CreateShaderResourceView(unbacked.get(), srvDesc, { .name = "SelfTest::UnbackedSRV" });
			a_check(IsUnbacked(unbackedSrv.get()), "a view of an unbacked texture is unbacked");
			Retarget(unbacked.get(), { .wrap = first.get(), .desc = firstDesc });
			a_check(!IsUnbacked(unbacked.get()) && Unwrap(unbacked.get()) == first.get(), "a retargeted unbacked handle is backed");
			unbackedSrv = nullptr;
			unbacked = nullptr;
			(void)TakeRetired();
			first = nullptr;
			retired = TakeRetired();
			a_check(retired.size() == 1 && !firstWatched.expired(), "the first object's destruction queues its owner");
			retired.clear();
			a_check(firstWatched.expired(), "the first owner is released once taken from the queue");
		}

		void Paired(Checks& a_check)
		{
			auto device = CreateDevice({ .name = "SelfTest::PairedDevice" });
			auto context = CreateDeviceContext({ .name = "SelfTest::PairedContext" });
			a_check(!PairDeviceAndContext(device.get(), nullptr), "a device pairs only with a context handle");
			a_check(PairDeviceAndContext(device.get(), context.get()), "a device and a context pair");
			winrt::com_ptr<ID3D11DeviceContext> immediate;
			device->GetImmediateContext(immediate.put());
			a_check(immediate.get() == context.get(), "a paired device answers GetImmediateContext with its context");
			winrt::com_ptr<ID3D11Device> owner;
			context->GetDevice(owner.put());
			a_check(owner.get() == device.get(), "a paired context answers GetDevice with its device");
			immediate = nullptr;
			owner = nullptr;
			// One handle of each class that answers GetDevice with the paired device.
			D3D11_TEXTURE2D_DESC textureDesc{ 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
			auto texture = CreateTexture2D(textureDesc, { .name = "SelfTest::PairedTexture" });
			D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
			viewDesc.Format = textureDesc.Format;
			viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			viewDesc.Texture2D.MipLevels = 1;
			auto view = CreateShaderResourceView(texture.get(), viewDesc, { .name = "SelfTest::PairedSRV" });
			auto shader = CreateVertexShader({ .name = "SelfTest::PairedVS" });
			auto query = CreateQuery({ D3D11_QUERY_EVENT, 0 }, { .name = "SelfTest::PairedQuery" });
			const auto answersPaired = [&](ID3D11DeviceChild* a_object, Kind a_kind) {
				winrt::com_ptr<ID3D11Device> answered;
				a_object->GetDevice(answered.put());
				a_check(answered.get() == device.get(), std::string(InterfaceName(a_kind)) + " answers GetDevice with the paired device");
			};
			answersPaired(texture.get(), Kind::Texture2D);
			answersPaired(view.get(), Kind::ShaderResourceView);
			answersPaired(shader.get(), Kind::VertexShader);
			answersPaired(query.get(), Kind::Query);
			a_check(device->AddRef() == 2 && device->Release() == 1, "the device's count is balanced after GetDevice");
			a_check(context->AddRef() == 3 && context->Release() == 2, "the context is held once by the device");
			device = nullptr;
			CheckTrip(a_check, Kind::DeviceContext, "GetDevice", [&] {
				auto* out = reinterpret_cast<ID3D11Device*>(1);
				context->GetDevice(&out);
				return out == nullptr;
			});
			CheckGetDevice(a_check, texture.get(), Kind::Texture2D);
			CheckGetDevice(a_check, query.get(), Kind::Query);
			CheckFinalRelease(a_check, context, Kind::DeviceContext);
		}

		void Attached(Checks& a_check)
		{
			(void)TakeRetired();
			auto owner = std::make_shared<int>(2);
			std::weak_ptr<int> watched = owner;
			auto* object = new FakeChild<ID3D11DeviceChild>;
			a_check(AttachGraphResource(object, nullptr, std::move(owner)), "AttachGraphResource ties an owner to a plain object");
			a_check(!IsHandle(object) && GraphResourceOf(object) == nullptr, "a plain object without a graph resource has none");
			a_check(!watched.expired() && TakeRetired().empty(), "the owner lives while the object does");
			std::thread([object] { object->Release(); }).join();
			auto retired = TakeRetired();
			a_check(retired.size() == 1 && !watched.expired(), "the object's destruction queues the owner for ServiceRetired");
			retired.clear();
			a_check(watched.expired(), "the owner is freed once taken from the queue");
			a_check(GraphResourceOf(nullptr) == nullptr, "GraphResourceOf takes null");
		}

		void Threads(Checks& a_check)
		{
			auto owner = std::make_shared<int>(1);
			std::weak_ptr<int> watched = owner;
			const D3D11_BUFFER_DESC desc{ 64, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
			auto buffer = CreateBuffer(desc, { .name = "SelfTest::Threads", .owner = std::move(owner) });
			(void)TakeRetired();
			constexpr int kThreads = 4, kRounds = 20000;
			std::vector<std::thread> threads;
			for (int t = 0; t < kThreads; ++t)
				threads.emplace_back([object = buffer.get()] {
					for (int i = 0; i < kRounds; ++i) {
						object->AddRef();
						object->Release();
					}
				});
			for (auto& thread : threads)
				thread.join();
			a_check(buffer->AddRef() == 2 && buffer->Release() == 1, "AddRef and Release from several threads keep the count");
			auto* last = buffer.detach();
			std::thread([last] { last->Release(); }).join();
			auto retired = TakeRetired();
			a_check(retired.size() == 1 && !watched.expired(), "the last Release queues the owner for ServiceRetired");
			retired.clear();
			a_check(watched.expired(), "the owner is freed once taken from the queue");
		}

		void Callers(Checks& a_check)
		{
			const auto id = static_cast<std::uint64_t>(REL::Module::IsAE() ? 77253 : 75467);
			const auto address = REL::RelocationID(75467, 77253).address() + 0x10;
			const auto text = DescribeCaller(reinterpret_cast<const void*>(address));
			a_check(text.find(fmt::format("(ID {}+0x10)", id)) != std::string::npos, fmt::format("a game address names its Address Library ID ({})", text));
			const auto own = DescribeCaller(reinterpret_cast<const void*>(&Run));
			a_check(own.find("+0x") != std::string::npos && own.find("another plugin") == std::string::npos, fmt::format("CS's own address names its module ({})", own));
		}
	}

	bool Requested()
	{
		return Switches::On("CS_ORG_TRIPWIRE_SELFTEST");
	}

	void Run()
	{
		Detail::SetSelfTestRunning(true);
		Checks check;
		Resources(check);
		ShadersAndStates(check);
		DeviceObjects(check);
		Guest(check);
		Nested(check);
		Retargets(check);
		Paired(check);
		Attached(check);
		Threads(check);
		Callers(check);
		(void)TakeRetired();
		Detail::ClearSites();
		Detail::SetSelfTestRunning(false);
		if (check.failed)
			logger::error("[ORG] tripwire self-test: FAIL ({} of {} checks failed)", check.failed, check.total);
		else
			logger::info("[ORG] tripwire self-test: PASS ({} checks, {} interfaces)", check.total, static_cast<int>(Kind::Count));
	}
}
