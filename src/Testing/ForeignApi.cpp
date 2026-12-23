// The test command "foreignapi": the D3D11 calls a plugin makes around its own drawing. See ForeignApi.h.
#include "Testing/ForeignApi.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "EnginePorts/Tripwire/GuestDevice.h"
#	include "EnginePorts/Tripwire/Tripwire.h"
#	include "Globals.h"
#	include "RenderGraph/Backend.h"
#	include "RenderGraph/Native/Native.h"
#	include "Testing/ForeignCall.h"

#	include <d3d11_4.h>
#	include <d3dcompiler.h>

#	include <algorithm>
#	include <array>
#	include <cstring>
#	include <functional>
#	include <memory>
#	include <mutex>
#	include <string>
#	include <string_view>
#	include <utility>
#	include <vector>

namespace Testing::ForeignApi
{
	namespace
	{
		namespace Tripwire = RenderGraph::Engine::Tripwire;
		using Testing::ForeignCall::Foreign;
		using Testing::ForeignCall::Stub;

		struct ApiResult
		{
			std::mutex lock;
			bool done = false;
			std::uint32_t checks = 0;
			std::string failed;  // the failed calls' names
		};
		ApiResult& GetApiResult()
		{
			static ApiResult s_result;
			return s_result;
		}

		/** @brief An engine target's handles, as a plugin takes them. Main thread. */
		const RE::BSGraphics::RenderTargetData& EngineTarget(RE::RENDER_TARGETS::RENDER_TARGET a_target)
		{
			return globals::game::renderer->GetRuntimeData().renderTargets[a_target];  // engine-read: a test command's task on the game thread
		}

		void Expect(bool a_ok, std::string_view a_call, std::string_view a_what)
		{
			auto& result = GetApiResult();
			std::lock_guard guard(result.lock);
			++result.checks;
			if (a_ok)
				return;
			logger::error("[TEST] foreignapi: FAIL {}: {}", a_call, a_what);
			if (result.failed.find(a_call) == std::string::npos)
				result.failed += fmt::format("{}{}", result.failed.empty() ? "" : ", ", a_call);
		}

		/** @brief A context method called as a plugin's. The arguments go as they are given, so each must have its parameter's size. */
		template <class... A>
		void Context(std::string_view a_name, A... a_arguments)
		{
			auto* const context = Tripwire::EngineContext();
			const auto method = Foreign<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, A...)>(context, Tripwire::Kind::DeviceContext, a_name);
			if (!method)
				return Expect(false, a_name, "no such method in Tripwire's slot names");
			method(context, a_arguments...);
		}

		/** @brief A device method called as a plugin's, which must succeed and make an object. */
		template <class T, class... A>
		winrt::com_ptr<T> Create(std::string_view a_name, A... a_arguments)
		{
			auto* const device = Tripwire::EngineDevice();
			winrt::com_ptr<T> made;
			const auto method = Foreign<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, A..., T**)>(device, Tripwire::Kind::Device, a_name);
			const HRESULT result = method ? method(device, a_arguments..., made.put()) : E_NOTIMPL;
			Expect(SUCCEEDED(result) && made, a_name, fmt::format("made nothing ({:#x})", static_cast<std::uint32_t>(result)));
			return made;
		}

		/** @brief QueryInterface as a plugin's call. */
		template <class T>
		HRESULT Query(IUnknown* a_object, winrt::com_ptr<T>& a_out)
		{
			using QueryFn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, REFIID, void**);
			const auto query = reinterpret_cast<QueryFn>(Stub((*reinterpret_cast<void***>(a_object))[0]));
			return query(a_object, __uuidof(T), a_out.put_void());
		}

		/** @brief a_object's GetDevice as a plugin's call must give the engine's device handle. */
		void ExpectDevice(ID3D11DeviceChild* a_object, std::string_view a_what)
		{
			if (!a_object)
				return;
			constexpr std::size_t kGetDevice = 3;
			using GetDeviceFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceChild*, ID3D11Device**);
			const auto getDevice = reinterpret_cast<GetDeviceFn>(Stub((*reinterpret_cast<void***>(a_object))[kGetDevice]));
			winrt::com_ptr<ID3D11Device> device;
			getDevice(a_object, device.put());
			Expect(device.get() == Tripwire::EngineDevice(), "GetDevice", fmt::format("{} answers {} instead of the engine's device", a_what, fmt::ptr(device.get())));
		}

		constexpr std::string_view kSource = R"(
struct V { float4 position : SV_Position; };
struct Factors { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
V VSMain(float2 position : POSITION) { V o; o.position = float4(position, 0, 1); return o; }
float4 PSMain() : SV_Target { return 1; }
[numthreads(1, 1, 1)] void CSMain() {}
[maxvertexcount(3)] void GSMain(triangle V v[3], inout TriangleStream<V> s) { for (uint i = 0; i < 3; ++i) s.Append(v[i]); }
Factors Patch(InputPatch<V, 3> p) { Factors f; f.edges[0] = f.edges[1] = f.edges[2] = 1; f.inside = 1; return f; }
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)] [patchconstantfunc("Patch")]
V HSMain(InputPatch<V, 3> p, uint i : SV_OutputControlPointID) { return p[i]; }
[domain("tri")] V DSMain(Factors f, float3 b : SV_DomainLocation, const OutputPatch<V, 3> p)
{
	V o;
	o.position = p[0].position * b.x + p[1].position * b.y + p[2].position * b.z;
	return o;
}
)";

		winrt::com_ptr<ID3DBlob> Compile(const char* a_entry, const char* a_target)
		{
			winrt::com_ptr<ID3DBlob> blob, errors;
			const HRESULT result = D3DCompile(kSource.data(), kSource.size(), "ForeignApi.hlsl", nullptr, nullptr, a_entry, a_target, 0, 0, blob.put(), errors.put());
			Expect(SUCCEEDED(result), a_entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "the test shader did not compile");
			return blob;
		}

		/** @brief One object of every kind the state takes, made by the plugin on the engine's device. */
		struct PluginObjects
		{
			winrt::com_ptr<ID3D11Texture1D> texture1;
			winrt::com_ptr<ID3D11Texture2D> sampled, target, depth, stored, stored2;
			winrt::com_ptr<ID3D11Texture3D> texture3;
			winrt::com_ptr<ID3D11Buffer> constants, vertices, indices, streamed;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11RenderTargetView> rtv;
			winrt::com_ptr<ID3D11DepthStencilView> dsv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav, uav2;
			winrt::com_ptr<ID3D11VertexShader> vs;
			winrt::com_ptr<ID3D11PixelShader> ps;
			winrt::com_ptr<ID3D11ComputeShader> cs;
			winrt::com_ptr<ID3D11GeometryShader> gs;
			winrt::com_ptr<ID3D11HullShader> hs;
			winrt::com_ptr<ID3D11DomainShader> ds;
			winrt::com_ptr<ID3D11InputLayout> layout;
			winrt::com_ptr<ID3D11BlendState> blend;
			winrt::com_ptr<ID3D11DepthStencilState> depthState;
			winrt::com_ptr<ID3D11RasterizerState> raster;
			winrt::com_ptr<ID3D11SamplerState> sampler;
			winrt::com_ptr<ID3D11Query> query;
			winrt::com_ptr<ID3D11Predicate> predicate;
		};

		constexpr D3D11_TEXTURE1D_DESC kTexture1{ 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		constexpr D3D11_TEXTURE3D_DESC kTexture3{ 8, 8, 8, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		constexpr D3D11_QUERY_DESC kEvent{ D3D11_QUERY_EVENT, 0 };
		constexpr D3D11_INPUT_ELEMENT_DESC kElement{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };

		D3D11_TEXTURE2D_DESC Texture2(DXGI_FORMAT a_format, UINT a_bind)
		{
			return { 16, 16, 1, 1, a_format, { 1, 0 }, D3D11_USAGE_DEFAULT, a_bind, 0, 0 };
		}

		D3D11_BUFFER_DESC BufferOf(UINT a_bind)
		{
			return { 256, D3D11_USAGE_DEFAULT, a_bind, 0, 0, 0 };
		}

		/** @brief ImGui's blend, whose alpha the overlay needs replaced: the getter must not show the replacement. */
		D3D11_BLEND_DESC LayeredBlend()
		{
			D3D11_BLEND_DESC desc{};
			desc.RenderTarget[0] = { TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_ZERO,
				D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
			return desc;
		}

		const CD3D11_DEPTH_STENCIL_DESC kDepthState{ CD3D11_DEFAULT{} };
		const CD3D11_RASTERIZER_DESC kRaster{ CD3D11_DEFAULT{} };
		const CD3D11_SAMPLER_DESC kSampler{ CD3D11_DEFAULT{} };

		/** @brief Makes the plugin's objects. False when one is missing (each is a failed check of its own). */
		bool Make(PluginObjects& a_out)
		{
			using Data = const D3D11_SUBRESOURCE_DATA*;
			constexpr Data kNoData = nullptr;
			const auto texture2 = [&](DXGI_FORMAT a_format, UINT a_bind) {
				const auto desc = Texture2(a_format, a_bind);
				return Create<ID3D11Texture2D>("CreateTexture2D", &desc, kNoData);
			};
			const auto buffer = [&](UINT a_bind) {
				const auto desc = BufferOf(a_bind);
				return Create<ID3D11Buffer>("CreateBuffer", &desc, kNoData);
			};
			a_out.texture1 = Create<ID3D11Texture1D>("CreateTexture1D", &kTexture1, kNoData);
			a_out.texture3 = Create<ID3D11Texture3D>("CreateTexture3D", &kTexture3, kNoData);
			a_out.sampled = texture2(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
			a_out.target = texture2(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
			a_out.depth = texture2(DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL);
			a_out.stored = texture2(DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS);
			a_out.stored2 = texture2(DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS);
			a_out.constants = buffer(D3D11_BIND_CONSTANT_BUFFER);
			a_out.vertices = buffer(D3D11_BIND_VERTEX_BUFFER);
			a_out.indices = buffer(D3D11_BIND_INDEX_BUFFER);
			a_out.streamed = buffer(D3D11_BIND_STREAM_OUTPUT);
			const auto resource = [](const auto& a_object) { return static_cast<ID3D11Resource*>(a_object.get()); };
			a_out.srv = Create<ID3D11ShaderResourceView>("CreateShaderResourceView", resource(a_out.sampled), static_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC*>(nullptr));
			a_out.rtv = Create<ID3D11RenderTargetView>("CreateRenderTargetView", resource(a_out.target), static_cast<const D3D11_RENDER_TARGET_VIEW_DESC*>(nullptr));
			a_out.dsv = Create<ID3D11DepthStencilView>("CreateDepthStencilView", resource(a_out.depth), static_cast<const D3D11_DEPTH_STENCIL_VIEW_DESC*>(nullptr));
			a_out.uav = Create<ID3D11UnorderedAccessView>("CreateUnorderedAccessView", resource(a_out.stored), static_cast<const D3D11_UNORDERED_ACCESS_VIEW_DESC*>(nullptr));
			a_out.uav2 = Create<ID3D11UnorderedAccessView>("CreateUnorderedAccessView", resource(a_out.stored2), static_cast<const D3D11_UNORDERED_ACCESS_VIEW_DESC*>(nullptr));

			const auto shader = [&]<class T>(winrt::com_ptr<T>& a_shader, std::string_view a_method, const char* a_entry, const char* a_target) {
				const auto code = Compile(a_entry, a_target);
				if (code)
					a_shader = Create<T>(a_method, static_cast<const void*>(code->GetBufferPointer()), code->GetBufferSize(), static_cast<ID3D11ClassLinkage*>(nullptr));
				return code;
			};
			const auto vertexCode = shader(a_out.vs, "CreateVertexShader", "VSMain", "vs_5_0");
			shader(a_out.ps, "CreatePixelShader", "PSMain", "ps_5_0");
			shader(a_out.cs, "CreateComputeShader", "CSMain", "cs_5_0");
			shader(a_out.gs, "CreateGeometryShader", "GSMain", "gs_5_0");
			shader(a_out.hs, "CreateHullShader", "HSMain", "hs_5_0");
			shader(a_out.ds, "CreateDomainShader", "DSMain", "ds_5_0");
			if (vertexCode)
				a_out.layout = Create<ID3D11InputLayout>("CreateInputLayout", &kElement, 1u, static_cast<const void*>(vertexCode->GetBufferPointer()), vertexCode->GetBufferSize());

			const auto blend = LayeredBlend();
			a_out.blend = Create<ID3D11BlendState>("CreateBlendState", &blend);
			a_out.depthState = Create<ID3D11DepthStencilState>("CreateDepthStencilState", static_cast<const D3D11_DEPTH_STENCIL_DESC*>(&kDepthState));
			a_out.raster = Create<ID3D11RasterizerState>("CreateRasterizerState", static_cast<const D3D11_RASTERIZER_DESC*>(&kRaster));
			a_out.sampler = Create<ID3D11SamplerState>("CreateSamplerState", static_cast<const D3D11_SAMPLER_DESC*>(&kSampler));
			a_out.query = Create<ID3D11Query>("CreateQuery", &kEvent);
			const D3D11_QUERY_DESC predicate{ D3D11_QUERY_OCCLUSION_PREDICATE, 0 };
			a_out.predicate = Create<ID3D11Predicate>("CreatePredicate", &predicate);

			return a_out.srv && a_out.rtv && a_out.dsv && a_out.uav && a_out.uav2 && a_out.vs && a_out.ps && a_out.cs && a_out.gs && a_out.hs && a_out.ds &&
			       a_out.layout && a_out.blend && a_out.depthState && a_out.raster && a_out.sampler && a_out.predicate && a_out.constants && a_out.vertices &&
			       a_out.indices && a_out.streamed;
		}

		void CheckPluginDevices(const PluginObjects& a_objects)
		{
			ExpectDevice(a_objects.texture1.get(), "the plugin's Texture1D");
			ExpectDevice(a_objects.sampled.get(), "the plugin's Texture2D");
			ExpectDevice(a_objects.texture3.get(), "the plugin's Texture3D");
			ExpectDevice(a_objects.constants.get(), "the plugin's Buffer");
			ExpectDevice(a_objects.srv.get(), "the plugin's ShaderResourceView");
			ExpectDevice(a_objects.rtv.get(), "the plugin's RenderTargetView");
			ExpectDevice(a_objects.dsv.get(), "the plugin's DepthStencilView");
			ExpectDevice(a_objects.uav.get(), "the plugin's UnorderedAccessView");
			ExpectDevice(a_objects.vs.get(), "the plugin's VertexShader");
			ExpectDevice(a_objects.ps.get(), "the plugin's PixelShader");
			ExpectDevice(a_objects.cs.get(), "the plugin's ComputeShader");
			ExpectDevice(a_objects.gs.get(), "the plugin's GeometryShader");
			ExpectDevice(a_objects.hs.get(), "the plugin's HullShader");
			ExpectDevice(a_objects.ds.get(), "the plugin's DomainShader");
			ExpectDevice(a_objects.layout.get(), "the plugin's InputLayout");
			ExpectDevice(a_objects.blend.get(), "the plugin's BlendState");
			ExpectDevice(a_objects.depthState.get(), "the plugin's DepthStencilState");
			ExpectDevice(a_objects.raster.get(), "the plugin's RasterizerState");
			ExpectDevice(a_objects.sampler.get(), "the plugin's SamplerState");
			ExpectDevice(a_objects.query.get(), "the plugin's Query");
			ExpectDevice(a_objects.predicate.get(), "the plugin's Predicate");
			ExpectDevice(Tripwire::EngineContext(), "the engine's context");

			// CS reads side textures by their real device, so its own calls must not get the handle.
			if (a_objects.sampled) {
				winrt::com_ptr<ID3D11Device> own;
				a_objects.sampled->GetDevice(own.put());
				Expect(own && !Tripwire::IsHandle(own.get()), "GetDevice", "CS's own call on a plugin's texture gets the handle instead of the side device");
			}

			// Its lists need the plugin's context on native Vulkan. D3D12 makes no deferred contexts for plugins.
			if (!RenderGraph::Backend::IsD3D12()) {
				const auto deferred = Create<ID3D11DeviceContext>("CreateDeferredContext", 0u);
				ExpectDevice(deferred.get(), "the plugin's deferred context");
				if (winrt::com_ptr<ID3D11CommandList> list; deferred && SUCCEEDED(deferred->FinishCommandList(FALSE, list.put())))
					ExpectDevice(list.get(), "the plugin's command list");
			}
		}

		/** @brief One handle of every kind, made as the engine makes them, and the engine's own frame target. */
		void CheckEngineDevices()
		{
			// Called from CS's code, so the device makes handles.
			auto* const device = Tripwire::EngineDevice();
			const auto check = [](HRESULT a_result, const auto& a_object, std::string_view a_what) {
				Expect(SUCCEEDED(a_result) && Tripwire::IsHandle(a_object.get()), "engine handles", fmt::format("no {} handle was made", a_what));
				ExpectDevice(a_object.get(), fmt::format("the engine's {}", a_what));
			};
			winrt::com_ptr<ID3D11Texture1D> texture1;
			check(device->CreateTexture1D(&kTexture1, nullptr, texture1.put()), texture1, "Texture1D");
			winrt::com_ptr<ID3D11Texture3D> texture3;
			check(device->CreateTexture3D(&kTexture3, nullptr, texture3.put()), texture3, "Texture3D");
			winrt::com_ptr<ID3D11Texture2D> colour, depth;
			const auto colourDesc = Texture2(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS);
			check(device->CreateTexture2D(&colourDesc, nullptr, colour.put()), colour, "Texture2D");
			const auto depthDesc = Texture2(DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL);
			check(device->CreateTexture2D(&depthDesc, nullptr, depth.put()), depth, "depth Texture2D");
			winrt::com_ptr<ID3D11Buffer> buffer;
			const auto bufferDesc = BufferOf(D3D11_BIND_CONSTANT_BUFFER);
			check(device->CreateBuffer(&bufferDesc, nullptr, buffer.put()), buffer, "Buffer");
			if (colour) {
				winrt::com_ptr<ID3D11ShaderResourceView> srv;
				check(device->CreateShaderResourceView(colour.get(), nullptr, srv.put()), srv, "ShaderResourceView");
				winrt::com_ptr<ID3D11RenderTargetView> rtv;
				check(device->CreateRenderTargetView(colour.get(), nullptr, rtv.put()), rtv, "RenderTargetView");
				winrt::com_ptr<ID3D11UnorderedAccessView> uav;
				check(device->CreateUnorderedAccessView(colour.get(), nullptr, uav.put()), uav, "UnorderedAccessView");
			}
			if (depth) {
				winrt::com_ptr<ID3D11DepthStencilView> dsv;
				check(device->CreateDepthStencilView(depth.get(), nullptr, dsv.put()), dsv, "DepthStencilView");
			}
			winrt::com_ptr<ID3D11BlendState> blend;
			const auto blendDesc = LayeredBlend();
			check(device->CreateBlendState(&blendDesc, blend.put()), blend, "BlendState");
			winrt::com_ptr<ID3D11DepthStencilState> depthState;
			check(device->CreateDepthStencilState(&kDepthState, depthState.put()), depthState, "DepthStencilState");
			winrt::com_ptr<ID3D11RasterizerState> raster;
			check(device->CreateRasterizerState(&kRaster, raster.put()), raster, "RasterizerState");
			winrt::com_ptr<ID3D11SamplerState> sampler;
			check(device->CreateSamplerState(&kSampler, sampler.put()), sampler, "SamplerState");
			winrt::com_ptr<ID3D11Query> query;
			check(device->CreateQuery(&kEvent, query.put()), query, "Query");
			winrt::com_ptr<ID3D11InputLayout> layout;
			check(device->CreateInputLayout(&kElement, 1, nullptr, 0, layout.put()), layout, "InputLayout");

			for (const auto& [target, name] : { std::pair{ RE::RENDER_TARGETS::kFRAMEBUFFER, "kFRAMEBUFFER" }, std::pair{ RE::RENDER_TARGETS::kLOCAL_MAP, "kLOCAL_MAP" } }) {
				const auto& data = EngineTarget(target);
				ExpectDevice(reinterpret_cast<ID3D11Texture2D*>(data.texture), fmt::format("{}'s texture", name));
				ExpectDevice(reinterpret_cast<ID3D11RenderTargetView*>(data.RTV), fmt::format("{}'s render target view", name));
				ExpectDevice(reinterpret_cast<ID3D11ShaderResourceView*>(data.SRV), fmt::format("{}'s shader resource view", name));
			}
		}

		constexpr std::array<const char*, 6> kStages{ "VS", "PS", "CS", "GS", "HS", "DS" };

		/** @brief The whole state of a context, as a plugin saves it around its drawing. References are held. */
		struct ContextState
		{
			struct Stage
			{
				std::array<winrt::com_ptr<ID3D11DeviceChild>, 4> srvs;
				std::array<winrt::com_ptr<ID3D11DeviceChild>, 2> constants, samplers;
				winrt::com_ptr<ID3D11DeviceChild> shader;
			};
			std::array<Stage, kStages.size()> stages;
			std::array<winrt::com_ptr<ID3D11DeviceChild>, 2> computeViews;
			std::array<winrt::com_ptr<ID3D11DeviceChild>, 8> targets, targetViews;
			winrt::com_ptr<ID3D11DeviceChild> depth;
			winrt::com_ptr<ID3D11DeviceChild> blend, depthState, raster, layout, indices, predicate;
			std::array<float, 4> blendFactor{ 1.0f, 1.0f, 1.0f, 1.0f };
			UINT sampleMask = 0xffffffffu, stencilRef = 0;
			UINT viewportCount = 0, scissorCount = 0;
			std::array<D3D11_VIEWPORT, 16> viewports{};
			std::array<D3D11_RECT, 16> scissors{};
			D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
			std::array<winrt::com_ptr<ID3D11DeviceChild>, 2> vertices;
			std::array<UINT, 2> strides{}, offsets{};
			DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
			UINT indexOffset = 0;
			std::array<winrt::com_ptr<ID3D11DeviceChild>, 4> streamed;
			BOOL predicateValue = FALSE;
		};

		/** @brief An array of interface pointers as the D3D11 methods take it, out of or into held references. */
		template <std::size_t N>
		struct Pointers
		{
			std::array<ID3D11DeviceChild*, N> items{};

			Pointers() = default;
			explicit Pointers(const std::array<winrt::com_ptr<ID3D11DeviceChild>, N>& a_from)
			{
				for (std::size_t i = 0; i < N; ++i)
					items[i] = a_from[i].get();
			}
			void MoveTo(std::array<winrt::com_ptr<ID3D11DeviceChild>, N>& a_to)
			{
				for (std::size_t i = 0; i < N; ++i)
					a_to[i].attach(std::exchange(items[i], nullptr));
			}
		};

		// A getter that writes nothing must not pass for one that answers null.
		ID3D11DeviceChild* const kUnwritten = reinterpret_cast<ID3D11DeviceChild*>(std::uintptr_t{ 1 });

		template <std::size_t N, class... A>
		void GetArray(const std::string& a_name, std::array<winrt::com_ptr<ID3D11DeviceChild>, N>& a_out, A... a_before)
		{
			Pointers<N> read;
			read.items.fill(kUnwritten);
			Context(a_name, a_before..., static_cast<UINT>(N), read.items.data());
			for (auto& item : read.items)
				if (item == kUnwritten) {
					Expect(false, a_name, "a slot was not written");
					item = nullptr;
				}
			read.MoveTo(a_out);
		}

		template <class... A>
		void GetOne(const std::string& a_name, winrt::com_ptr<ID3D11DeviceChild>& a_out, A... a_after)
		{
			ID3D11DeviceChild* read = kUnwritten;
			Context(a_name, &read, a_after...);
			Expect(read != kUnwritten, a_name, "nothing was written");
			a_out.attach(read == kUnwritten ? nullptr : read);
		}

		ContextState Save()
		{
			ContextState out;
			for (std::size_t i = 0; i < kStages.size(); ++i) {
				const std::string stage = kStages[i];
				auto& state = out.stages[i];
				GetArray(stage + "GetShaderResources", state.srvs, 0u);
				GetArray(stage + "GetConstantBuffers", state.constants, 0u);
				GetArray(stage + "GetSamplers", state.samplers, 0u);
				GetOne(stage + "GetShader", state.shader, static_cast<ID3D11ClassInstance**>(nullptr), static_cast<UINT*>(nullptr));
			}
			GetArray("CSGetUnorderedAccessViews", out.computeViews, 0u);
			Pointers<8> targets;
			ID3D11DeviceChild* depth = nullptr;
			Context("OMGetRenderTargets", 8u, targets.items.data(), &depth);
			targets.MoveTo(out.targets);
			out.depth.attach(depth);
			GetArray("OMGetRenderTargetsAndUnorderedAccessViews", out.targetViews, 0u, static_cast<ID3D11RenderTargetView**>(nullptr),
				static_cast<ID3D11DepthStencilView**>(nullptr), 0u);
			GetOne("OMGetBlendState", out.blend, out.blendFactor.data(), &out.sampleMask);
			GetOne("OMGetDepthStencilState", out.depthState, &out.stencilRef);
			GetOne("RSGetState", out.raster);
			out.viewportCount = static_cast<UINT>(out.viewports.size());
			Context("RSGetViewports", &out.viewportCount, out.viewports.data());
			out.scissorCount = static_cast<UINT>(out.scissors.size());
			Context("RSGetScissorRects", &out.scissorCount, out.scissors.data());
			GetOne("IAGetInputLayout", out.layout);
			Context("IAGetPrimitiveTopology", &out.topology);
			Pointers<2> vertices;
			Context("IAGetVertexBuffers", 0u, 2u, vertices.items.data(), out.strides.data(), out.offsets.data());
			vertices.MoveTo(out.vertices);
			GetOne("IAGetIndexBuffer", out.indices, &out.indexFormat, &out.indexOffset);
			GetArray("SOGetTargets", out.streamed);
			GetOne("GetPredication", out.predicate, &out.predicateValue);
			return out;
		}

		void Restore(const ContextState& a_state)
		{
			for (std::size_t i = 0; i < kStages.size(); ++i) {
				const std::string stage = kStages[i];
				const auto& state = a_state.stages[i];
				Context(stage + "SetShaderResources", 0u, 4u, Pointers(state.srvs).items.data());
				Context(stage + "SetConstantBuffers", 0u, 2u, Pointers(state.constants).items.data());
				Context(stage + "SetSamplers", 0u, 2u, Pointers(state.samplers).items.data());
				Context(stage + "SetShader", state.shader.get(), static_cast<ID3D11ClassInstance* const*>(nullptr), 0u);
			}
			constexpr std::array<UINT, 8> kKeepCounts{ ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
			Context("CSSetUnorderedAccessViews", 0u, 2u, Pointers(a_state.computeViews).items.data(), kKeepCounts.data());
			UINT targetCount = 0, viewEnd = 0;
			for (UINT i = 0; i < 8; ++i) {
				targetCount = a_state.targets[i] ? i + 1 : targetCount;
				viewEnd = a_state.targetViews[i] ? i + 1 : viewEnd;
			}
			const Pointers targets(a_state.targets), views(a_state.targetViews);
			if (viewEnd > targetCount)
				Context("OMSetRenderTargetsAndUnorderedAccessViews", targetCount, targets.items.data(), a_state.depth.get(), targetCount, viewEnd - targetCount,
					views.items.data() + targetCount, kKeepCounts.data());
			else
				Context("OMSetRenderTargets", 8u, targets.items.data(), a_state.depth.get());
			Context("OMSetBlendState", a_state.blend.get(), a_state.blendFactor.data(), a_state.sampleMask);
			Context("OMSetDepthStencilState", a_state.depthState.get(), a_state.stencilRef);
			Context("RSSetState", a_state.raster.get());
			Context("RSSetViewports", a_state.viewportCount, a_state.viewportCount ? a_state.viewports.data() : nullptr);
			Context("RSSetScissorRects", a_state.scissorCount, a_state.scissorCount ? a_state.scissors.data() : nullptr);
			Context("IASetInputLayout", a_state.layout.get());
			Context("IASetPrimitiveTopology", a_state.topology);
			Context("IASetVertexBuffers", 0u, 2u, Pointers(a_state.vertices).items.data(), a_state.strides.data(), a_state.offsets.data());
			Context("IASetIndexBuffer", a_state.indices.get(), a_state.indexFormat, a_state.indexOffset);
			constexpr std::array<UINT, 4> kStart{};
			Context("SOSetTargets", 4u, Pointers(a_state.streamed).items.data(), kStart.data());
			Context("SetPredication", a_state.predicate.get(), a_state.predicateValue);
		}

		using NamedValues = std::vector<std::pair<std::string, std::string>>;

		/** @brief The state as text by the getter that answers it, so a difference names the call. */
		NamedValues Values(const ContextState& a_state)
		{
			NamedValues out;
			const auto one = [](const winrt::com_ptr<ID3D11DeviceChild>& a_object) { return fmt::format("{} ", fmt::ptr(a_object.get())); };
			const auto many = [&](const auto& a_objects) {
				std::string text;
				for (const auto& object : a_objects)
					text += one(object);
				return text;
			};
			for (std::size_t i = 0; i < kStages.size(); ++i) {
				const std::string stage = kStages[i];
				const auto& state = a_state.stages[i];
				out.emplace_back(stage + "GetShaderResources", many(state.srvs));
				out.emplace_back(stage + "GetConstantBuffers", many(state.constants));
				out.emplace_back(stage + "GetSamplers", many(state.samplers));
				out.emplace_back(stage + "GetShader", one(state.shader));
			}
			out.emplace_back("CSGetUnorderedAccessViews", many(a_state.computeViews));
			out.emplace_back("OMGetRenderTargets", many(a_state.targets) + one(a_state.depth));
			out.emplace_back("OMGetRenderTargetsAndUnorderedAccessViews", many(a_state.targetViews));
			const auto& factor = a_state.blendFactor;
			out.emplace_back("OMGetBlendState", fmt::format("{}{} {} {} {} {:#x}", one(a_state.blend), factor[0], factor[1], factor[2], factor[3], a_state.sampleMask));
			out.emplace_back("OMGetDepthStencilState", fmt::format("{}{}", one(a_state.depthState), a_state.stencilRef));
			out.emplace_back("RSGetState", one(a_state.raster));
			std::string viewports = fmt::format("{}:", a_state.viewportCount);
			for (UINT i = 0; i < (std::min)(a_state.viewportCount, 16u); ++i) {
				const auto& v = a_state.viewports[i];
				viewports += fmt::format(" ({} {} {} {} {} {})", v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth);
			}
			out.emplace_back("RSGetViewports", viewports);
			std::string scissors = fmt::format("{}:", a_state.scissorCount);
			for (UINT i = 0; i < (std::min)(a_state.scissorCount, 16u); ++i) {
				const auto& r = a_state.scissors[i];
				scissors += fmt::format(" ({} {} {} {})", r.left, r.top, r.right, r.bottom);
			}
			out.emplace_back("RSGetScissorRects", scissors);
			out.emplace_back("IAGetInputLayout", one(a_state.layout));
			out.emplace_back("IAGetPrimitiveTopology", fmt::format("{}", static_cast<int>(a_state.topology)));
			out.emplace_back("IAGetVertexBuffers",
				fmt::format("{}{} {} {} {}", many(a_state.vertices), a_state.strides[0], a_state.strides[1], a_state.offsets[0], a_state.offsets[1]));
			out.emplace_back("IAGetIndexBuffer", fmt::format("{}{} {}", one(a_state.indices), static_cast<int>(a_state.indexFormat), a_state.indexOffset));
			out.emplace_back("SOGetTargets", many(a_state.streamed));
			out.emplace_back("GetPredication", fmt::format("{}{}", one(a_state.predicate), a_state.predicateValue));
			return out;
		}

		void ExpectSame(const ContextState& a_expected, const ContextState& a_read, std::string_view a_when)
		{
			const auto expected = Values(a_expected), read = Values(a_read);
			for (std::size_t i = 0; i < expected.size(); ++i)
				Expect(expected[i].second == read[i].second, expected[i].first, fmt::format("{}: expected {}, read {}", a_when, expected[i].second, read[i].second));
		}

		/** @brief A state with something bound everywhere. No resource is bound twice in a way that makes D3D11 unbind it. */
		ContextState FullState(const PluginObjects& a_objects)
		{
			ContextState out;
			const std::array<ID3D11DeviceChild*, kStages.size()> shaders{ a_objects.vs.get(), a_objects.ps.get(), a_objects.cs.get(), a_objects.gs.get(),
				a_objects.hs.get(), a_objects.ds.get() };
			for (std::size_t i = 0; i < kStages.size(); ++i) {
				auto& stage = out.stages[i];
				// The slot differs by stage, so a stage answered with another's binds shows.
				stage.srvs[i % stage.srvs.size()].copy_from(a_objects.srv.get());
				stage.constants[i % 2].copy_from(a_objects.constants.get());
				stage.samplers[(i + 1) % 2].copy_from(a_objects.sampler.get());
				stage.shader.copy_from(shaders[i]);
			}
			out.computeViews[1].copy_from(a_objects.uav2.get());
			out.targets[0].copy_from(a_objects.rtv.get());
			out.targetViews[1].copy_from(a_objects.uav.get());
			out.depth.copy_from(a_objects.dsv.get());
			out.blend.copy_from(a_objects.blend.get());
			out.blendFactor = { 0.25f, 0.5f, 0.75f, 1.0f };
			out.sampleMask = 0x00ff00ffu;
			out.depthState.copy_from(a_objects.depthState.get());
			out.stencilRef = 7;
			out.raster.copy_from(a_objects.raster.get());
			out.viewportCount = 1;
			out.viewports[0] = { 1.0f, 2.0f, 8.0f, 9.0f, 0.0f, 1.0f };
			out.scissorCount = 2;
			out.scissors[0] = { 1, 2, 11, 12 };
			out.scissors[1] = { 3, 4, 13, 14 };
			out.layout.copy_from(a_objects.layout.get());
			out.topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
			out.vertices[1].copy_from(a_objects.vertices.get());
			out.strides = { 0, 8 };
			out.offsets = { 0, 16 };
			out.indices.copy_from(a_objects.indices.get());
			out.indexFormat = DXGI_FORMAT_R16_UINT;
			out.indexOffset = 4;
			out.streamed[0].copy_from(a_objects.streamed.get());
			out.predicate.copy_from(a_objects.predicate.get());
			out.predicateValue = TRUE;
			return out;
		}

		void CheckState(const PluginObjects& a_objects)
		{
			// A predicate must have been issued before it is set.
			Context("Begin", static_cast<ID3D11Asynchronous*>(a_objects.predicate.get()));
			Context("End", static_cast<ID3D11Asynchronous*>(a_objects.predicate.get()));

			Context("ClearState");
			const auto initial = Save();
			Expect(initial.targets[0] != nullptr, "OMGetRenderTargets", "the plugin's list does not start on the overlay");
			ExpectDevice(initial.targets[0].get(), "the bound render target");
			Expect(initial.viewportCount == 1 && initial.viewports[0].Width > 0.0f, "RSGetViewports", "the plugin's list does not start with the overlay's viewport");

			const auto full = FullState(a_objects);
			Restore(full);
			ExpectSame(full, Save(), "after its setter");

			// As a plugin does around its drawing: save, change everything, restore.
			const auto saved = Save();
			const ContextState empty{};
			Restore(empty);
			ExpectSame(empty, Save(), "after everything was unbound");
			Restore(saved);
			ExpectSame(full, Save(), "after a restore");
			Restore(initial);
			ExpectSame(initial, Save(), "after a restore of the state a list starts with");

			// The engine's frame target is the overlay to a plugin, and the blend it sets there is the one it reads.
			auto* const frame = reinterpret_cast<ID3D11DeviceChild*>(EngineTarget(RE::RENDER_TARGETS::kFRAMEBUFFER).RTV);
			Context("OMSetRenderTargets", 1u, &frame, static_cast<ID3D11DeviceChild*>(nullptr));
			Context("OMSetBlendState", a_objects.blend.get(), static_cast<const float*>(nullptr), 0xffffffffu);
			const auto onOverlay = Save();
			Expect(onOverlay.targets[0] == initial.targets[0], "OMGetRenderTargets", "the engine's frame target did not become the overlay");
			Expect(onOverlay.blend.get() == a_objects.blend.get(), "OMGetBlendState", "a blend set on the overlay reads back as another one");
			Context("ClearState");
			ExpectSame(initial, Save(), "after ClearState");

			// The engine's binds are its own: CS's call reads them, not the plugin's.
			Context("IASetPrimitiveTopology", D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ);
			D3D11_PRIMITIVE_TOPOLOGY engine{};
			Tripwire::EngineContext()->IAGetPrimitiveTopology(&engine);
			Expect(engine != D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ, "IASetPrimitiveTopology", "a plugin's bind reached the engine's state");
			Context("ClearState");
		}

		void CheckInterfaces()
		{
			for (const auto& [object, name] : { std::pair{ static_cast<IUnknown*>(Tripwire::EngineContext()), "context" }, std::pair{ static_cast<IUnknown*>(Tripwire::EngineDevice()), "device" } }) {
				winrt::com_ptr<ID3D11Multithread> threads;
				const HRESULT result = Query(object, threads);
				Expect(SUCCEEDED(result) && threads, "QueryInterface", fmt::format("the {} has no ID3D11Multithread ({:#x})", name, static_cast<std::uint32_t>(result)));
				if (!threads)
					continue;
				const BOOL before = threads->SetMultithreadProtected(TRUE);
				Expect(threads->GetMultithreadProtected() == TRUE, "GetMultithreadProtected", "does not answer what was set");
				threads->Enter();
				threads->Leave();
				Expect(threads->SetMultithreadProtected(before) == TRUE, "SetMultithreadProtected", "does not return the previous value");
				winrt::com_ptr<IUnknown> identity, own;
				Expect(SUCCEEDED(Query(static_cast<IUnknown*>(threads.get()), identity)) && SUCCEEDED(Query(object, own)) && identity == own, "QueryInterface",
					fmt::format("the {}'s ID3D11Multithread is another COM object", name));
			}
			winrt::com_ptr<ID3D11DeviceContext1> context1;
			Expect(Query(Tripwire::EngineContext(), context1) == E_NOINTERFACE && !context1, "QueryInterface", "ID3D11DeviceContext1 is not refused with E_NOINTERFACE");
			winrt::com_ptr<ID3D11Device1> device1;
			Expect(Query(Tripwire::EngineDevice(), device1) == E_NOINTERFACE && !device1, "QueryInterface", "ID3D11Device1 is not refused with E_NOINTERFACE");
		}

		constexpr std::string_view kFrameSource = R"(
cbuffer Constants : register(b0) { float4 Colour; };
Texture2D<float4> Source : register(t0);
float4 VSMain(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id << 1) & 2, id & 2); return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }
float4 PSMain(float4 position : SV_Position) : SV_Target { return Source.Load(int3(uint2(position.xy) % 16, 0)) + Colour; }
)";

		using Texel = std::array<std::uint8_t, 4>;

		/** @brief A staging texture the plugin copied into, and what must be in it once the copy ran. */
		struct PendingRead
		{
			std::string name;
			winrt::com_ptr<ID3D11Texture2D> staging;
			std::function<void(const D3D11_MAPPED_SUBRESOURCE&, const D3D11_TEXTURE2D_DESC&)> verify;
		};

		/** @brief A plugin's work over several updates (UpdateFrames): what it draws with and what it still waits to read. */
		struct Frames
		{
			std::uint32_t update = 0;
			winrt::com_ptr<ID3D11VertexShader> vs;
			winrt::com_ptr<ID3D11PixelShader> ps;
			winrt::com_ptr<ID3D11Buffer> constants, appended;
			winrt::com_ptr<ID3D11BlendState> add;
			struct Target
			{
				winrt::com_ptr<ID3D11Texture2D> texture;
				winrt::com_ptr<ID3D11RenderTargetView> rtv;
				winrt::com_ptr<ID3D11ShaderResourceView> srv;
			};
			Target once, sum, passes, first, second;
			std::vector<PendingRead> reads;
		};

		std::unique_ptr<Frames>& GetFrames()
		{
			// Never destroyed: a run that ends early leaves D3D11 objects no device may be there for.
			static auto* s_frames = new std::unique_ptr<Frames>;
			return *s_frames;
		}

		constexpr std::uint32_t kDrawUpdates = 60;   // updates that draw
		constexpr std::uint32_t kLastUpdate = 180;   // a copy not read by then never ran
		constexpr Texel kOnce{ 200, 100, 50, 255 };  // drawn once by adding it, so a second run shows

		HRESULT MapAs(ID3D11Resource* a_resource, D3D11_MAP a_type, UINT a_flags, D3D11_MAPPED_SUBRESOURCE& a_out)
		{
			using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
			auto* const context = Tripwire::EngineContext();
			const auto map = Foreign<MapFn>(context, Tripwire::Kind::DeviceContext, "Map");
			return map ? map(context, a_resource, 0, a_type, a_flags, &a_out) : E_NOTIMPL;
		}

		winrt::com_ptr<ID3D11Texture2D> MakeStaging(D3D11_TEXTURE2D_DESC a_desc)
		{
			a_desc.Usage = D3D11_USAGE_STAGING;
			a_desc.BindFlags = 0;
			a_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			a_desc.MiscFlags = 0;
			return Create<ID3D11Texture2D>("CreateTexture2D", &a_desc, static_cast<const D3D11_SUBRESOURCE_DATA*>(nullptr));
		}

		void ExpectTexel(const D3D11_MAPPED_SUBRESOURCE& a_mapped, UINT a_x, const Texel& a_expected, std::string_view a_call, std::string_view a_what)
		{
			constexpr std::size_t kRow = 8;
			Texel read{};
			std::memcpy(read.data(), static_cast<const std::uint8_t*>(a_mapped.pData) + kRow * a_mapped.RowPitch + std::size_t(a_x) * read.size(), read.size());
			Expect(read == a_expected, a_call,
				fmt::format("{}: expected {} {} {} {}, read {} {} {} {}", a_what, a_expected[0], a_expected[1], a_expected[2], a_expected[3], read[0], read[1], read[2], read[3]));
		}

		bool MakeFrames(Frames& a_frames)
		{
			const auto compile = [](const char* a_entry, const char* a_target) {
				winrt::com_ptr<ID3DBlob> blob, errors;
				const HRESULT result = D3DCompile(kFrameSource.data(), kFrameSource.size(), "ForeignApiFrames.hlsl", nullptr, nullptr, a_entry, a_target, 0, 0, blob.put(), errors.put());
				Expect(SUCCEEDED(result), a_entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "the test shader did not compile");
				return blob;
			};
			const auto vsCode = compile("VSMain", "vs_5_0"), psCode = compile("PSMain", "ps_5_0");
			if (!vsCode || !psCode)
				return false;
			constexpr ID3D11ClassLinkage* kNoLinkage = nullptr;
			constexpr const D3D11_SUBRESOURCE_DATA* kNoData = nullptr;
			a_frames.vs = Create<ID3D11VertexShader>("CreateVertexShader", static_cast<const void*>(vsCode->GetBufferPointer()), vsCode->GetBufferSize(), kNoLinkage);
			a_frames.ps = Create<ID3D11PixelShader>("CreatePixelShader", static_cast<const void*>(psCode->GetBufferPointer()), psCode->GetBufferSize(), kNoLinkage);
			const D3D11_BUFFER_DESC constants{ sizeof(float) * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
			a_frames.constants = Create<ID3D11Buffer>("CreateBuffer", &constants, kNoData);
			const D3D11_BUFFER_DESC appended{ 256, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
			a_frames.appended = Create<ID3D11Buffer>("CreateBuffer", &appended, kNoData);
			D3D11_BLEND_DESC add{};
			add.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD,
				D3D11_COLOR_WRITE_ENABLE_ALL };
			a_frames.add = Create<ID3D11BlendState>("CreateBlendState", static_cast<const D3D11_BLEND_DESC*>(&add));
			for (auto* target : { &a_frames.once, &a_frames.sum, &a_frames.passes, &a_frames.first, &a_frames.second }) {
				const auto desc = Texture2(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
				target->texture = Create<ID3D11Texture2D>("CreateTexture2D", &desc, kNoData);
				if (!target->texture)
					return false;
				auto* const resource = static_cast<ID3D11Resource*>(target->texture.get());
				target->rtv = Create<ID3D11RenderTargetView>("CreateRenderTargetView", resource, static_cast<const D3D11_RENDER_TARGET_VIEW_DESC*>(nullptr));
				target->srv = Create<ID3D11ShaderResourceView>("CreateShaderResourceView", resource, static_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC*>(nullptr));
				if (!target->rtv || !target->srv)
					return false;
				constexpr std::array<float, 4> kBlack{};
				Context("ClearRenderTargetView", target->rtv.get(), kBlack.data());
			}
			return a_frames.vs && a_frames.ps && a_frames.constants && a_frames.appended && a_frames.add;
		}

		/** @brief One draw over a_viewport of a_target: a_source's texels plus a_colour. The colour goes through an update of one buffer. */
		void DrawOver(const Frames& a_frames, ID3D11RenderTargetView* a_target, const D3D11_VIEWPORT& a_viewport, ID3D11ShaderResourceView* a_source, const Texel& a_colour,
			ID3D11BlendState* a_blend)
		{
			std::array<float, 4> colour{};
			for (std::size_t i = 0; i < colour.size(); ++i)
				colour[i] = static_cast<float>(a_colour[i]) / 255.0f;
			Context("UpdateSubresource", static_cast<ID3D11Resource*>(a_frames.constants.get()), 0u, static_cast<const D3D11_BOX*>(nullptr),
				static_cast<const void*>(colour.data()), 0u, 0u);
			// The source was the target of a draw before it, and the target may be the source of one.
			ID3D11ShaderResourceView* view = nullptr;
			Context("PSSetShaderResources", 0u, 1u, &view);
			Context("OMSetRenderTargets", 1u, &a_target, static_cast<ID3D11DepthStencilView*>(nullptr));
			view = a_source;
			Context("PSSetShaderResources", 0u, 1u, &view);
			Context("RSSetViewports", 1u, &a_viewport);
			Context("RSSetState", static_cast<ID3D11RasterizerState*>(nullptr));
			Context("OMSetBlendState", a_blend, static_cast<const float*>(nullptr), 0xffffffffu);
			Context("OMSetDepthStencilState", static_cast<ID3D11DepthStencilState*>(nullptr), 0u);
			Context("IASetInputLayout", static_cast<ID3D11InputLayout*>(nullptr));
			Context("IASetPrimitiveTopology", D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			Context("VSSetShader", a_frames.vs.get(), static_cast<ID3D11ClassInstance* const*>(nullptr), 0u);
			Context("PSSetShader", a_frames.ps.get(), static_cast<ID3D11ClassInstance* const*>(nullptr), 0u);
			ID3D11Buffer* constants = a_frames.constants.get();
			Context("PSSetConstantBuffers", 0u, 1u, &constants);
			Context("Draw", 3u, 0u);
		}

		/** @brief The plugin's copy of an engine texture, at the size its GetDesc gives the plugin. */
		void CopyEngineTexture(Frames& a_frames, RE::RENDER_TARGETS::RENDER_TARGET a_target, std::string_view a_name, bool a_drawn)
		{
			auto* const texture = reinterpret_cast<ID3D11Texture2D*>(EngineTarget(a_target).texture);
			const auto getDesc = texture ? Foreign<void(STDMETHODCALLTYPE*)(ID3D11Texture2D*, D3D11_TEXTURE2D_DESC*)>(texture, Tripwire::Kind::Texture2D, "GetDesc") : nullptr;
			if (!getDesc)
				return Expect(false, "GetDesc", fmt::format("{} has no texture handle", a_name));
			D3D11_TEXTURE2D_DESC desc{};
			getDesc(texture, &desc);
			Expect(desc.Width > 1 && desc.Height > 1, "GetDesc", fmt::format("{} is {}x{} to a plugin", a_name, desc.Width, desc.Height));
			auto staging = MakeStaging(desc);
			if (!staging)
				return;
			Context("CopyResource", static_cast<ID3D11Resource*>(staging.get()), static_cast<ID3D11Resource*>(texture));
			D3D11_MAPPED_SUBRESOURCE mapped{};
			HRESULT result = MapAs(staging.get(), D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, mapped);
			Expect(result == DXGI_ERROR_WAS_STILL_DRAWING, "Map",
				fmt::format("a read of {}'s copy in its own update, not waiting, gives {:#x}", a_name, static_cast<std::uint32_t>(result)));
			if (SUCCEEDED(result))
				Context("Unmap", static_cast<ID3D11Resource*>(staging.get()), 0u);
			result = MapAs(staging.get(), D3D11_MAP_READ, 0, mapped);
			Expect(SUCCEEDED(result) && mapped.pData, "Map", fmt::format("a read of {}'s copy in its own update gives {:#x}", a_name, static_cast<std::uint32_t>(result)));
			if (SUCCEEDED(result))
				Context("Unmap", static_cast<ID3D11Resource*>(staging.get()), 0u);
			a_frames.reads.push_back({ fmt::format("the copy of {}", a_name), std::move(staging),
				[name = std::string(a_name), a_drawn](const D3D11_MAPPED_SUBRESOURCE& a_mapped, const D3D11_TEXTURE2D_DESC& a_desc) {
					// A target the frame did not draw is right with zeros.
					if (!a_drawn)
						return;
					bool any = false;
					for (UINT row = 0; row < a_desc.Height && !any; ++row) {
						const auto* bytes = static_cast<const std::uint8_t*>(a_mapped.pData) + std::size_t(row) * a_mapped.RowPitch;
						any = std::any_of(bytes, bytes + a_mapped.RowPitch, [](std::uint8_t a_byte) { return a_byte != 0; });
					}
					Expect(any, "CopyResource", fmt::format("the copy of {} is all zeros", name));
				} });
		}

		void ReadLater(Frames& a_frames, ID3D11Texture2D* a_texture, const Texel& a_expected, std::string_view a_what)
		{
			auto staging = MakeStaging(Texture2(DXGI_FORMAT_R8G8B8A8_UNORM, 0));
			if (!staging)
				return;
			Context("CopyResource", static_cast<ID3D11Resource*>(staging.get()), static_cast<ID3D11Resource*>(a_texture));
			a_frames.reads.push_back({ std::string(a_what), std::move(staging),
				[a_expected, what = std::string(a_what)](const D3D11_MAPPED_SUBRESOURCE& a_mapped, const D3D11_TEXTURE2D_DESC&) {
					ExpectTexel(a_mapped, 8, a_expected, "Draw", what);
				} });
		}

		void FirstUpdate(Frames& a_frames)
		{
			constexpr D3D11_VIEWPORT kWhole{ 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };
			constexpr Texel kNothing{};
			DrawOver(a_frames, a_frames.once.rtv.get(), kWhole, nullptr, kOnce, a_frames.add.get());

			// Two passes through one texture. Each reads what was drawn into it just before.
			constexpr Texel kFirst{ 10, 20, 30, 255 }, kSecond{ 90, 80, 70, 255 };
			DrawOver(a_frames, a_frames.passes.rtv.get(), kWhole, nullptr, kFirst, nullptr);
			DrawOver(a_frames, a_frames.first.rtv.get(), kWhole, a_frames.passes.srv.get(), kNothing, nullptr);
			DrawOver(a_frames, a_frames.passes.rtv.get(), kWhole, nullptr, kSecond, nullptr);
			DrawOver(a_frames, a_frames.second.rtv.get(), kWhole, a_frames.passes.srv.get(), kNothing, nullptr);
			auto wide = Texture2(DXGI_FORMAT_R8G8B8A8_UNORM, 0);
			wide.Width *= 2;
			if (auto staging = MakeStaging(wide)) {
				const auto copy = [&](UINT a_x, ID3D11Texture2D* a_from) {
					Context("CopySubresourceRegion", static_cast<ID3D11Resource*>(staging.get()), 0u, a_x, 0u, 0u, static_cast<ID3D11Resource*>(a_from), 0u,
						static_cast<const D3D11_BOX*>(nullptr));
				};
				copy(0, a_frames.first.texture.get());
				copy(16, a_frames.second.texture.get());
				a_frames.reads.push_back({ "two passes through one texture", std::move(staging),
					[=](const D3D11_MAPPED_SUBRESOURCE& a_mapped, const D3D11_TEXTURE2D_DESC&) {
						ExpectTexel(a_mapped, 8, kFirst, "Draw", "the first pass through the shared texture");
						ExpectTexel(a_mapped, 24, kSecond, "Draw", "the second pass through the shared texture");
					} });
			}

			// A plugin appends to a buffer it discarded before a draw that ended the list.
			D3D11_MAPPED_SUBRESOURCE mapped{};
			for (const auto type : { D3D11_MAP_WRITE_DISCARD, D3D11_MAP_WRITE_NO_OVERWRITE }) {
				const HRESULT result = MapAs(a_frames.appended.get(), type, 0, mapped);
				Expect(SUCCEEDED(result) && mapped.pData, "Map",
					fmt::format("a {} map gives {:#x}", type == D3D11_MAP_WRITE_DISCARD ? "discard" : "no-overwrite", static_cast<std::uint32_t>(result)));
				if (SUCCEEDED(result))
					Context("Unmap", static_cast<ID3D11Resource*>(a_frames.appended.get()), 0u);
				DrawOver(a_frames, reinterpret_cast<ID3D11RenderTargetView*>(EngineTarget(RE::RENDER_TARGETS::kFRAMEBUFFER).RTV), kWhole, nullptr, kNothing,
					a_frames.add.get());
			}

			CopyEngineTexture(a_frames, RE::RENDER_TARGETS::kMAIN, "kMAIN", true);
			CopyEngineTexture(a_frames, RE::RENDER_TARGETS::kLOCAL_MAP, "kLOCAL_MAP", false);
		}

		/** @brief Reads the copies that arrived, without waiting. */
		void ReadArrived(Frames& a_frames)
		{
			std::erase_if(a_frames.reads, [](const PendingRead& a_read) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				const HRESULT result = MapAs(a_read.staging.get(), D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, mapped);
				if (result == DXGI_ERROR_WAS_STILL_DRAWING)
					return false;
				Expect(SUCCEEDED(result) && mapped.pData, "Map", fmt::format("a read of {} gives {:#x}", a_read.name, static_cast<std::uint32_t>(result)));
				if (SUCCEEDED(result)) {
					D3D11_TEXTURE2D_DESC desc{};
					a_read.staging->GetDesc(&desc);
					if (mapped.pData)
						a_read.verify(mapped, desc);
					Context("Unmap", static_cast<ID3D11Resource*>(a_read.staging.get()), 0u);
				}
				return true;
			});
		}

		/** @brief One update of the plugin. False once it drew all it draws and read every copy, or gave up. */
		bool UpdateFrames(Frames& a_frames)
		{
			const auto update = a_frames.update++;
			if (update == 0) {
				if (!MakeFrames(a_frames))
					return false;
				FirstUpdate(a_frames);
			} else
				ReadArrived(a_frames);
			if (update < kDrawUpdates) {
				// One more in every update: an update no present showed counts too, and one shown for several frames counts once.
				constexpr D3D11_VIEWPORT kWhole{ 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };
				DrawOver(a_frames, a_frames.sum.rtv.get(), kWhole, nullptr, { 1, 2, 3, 0 }, a_frames.add.get());
				// The texture drawn in the first update, shown in every one.
				constexpr D3D11_VIEWPORT kCorner{ 32.0f, 32.0f, 128.0f, 128.0f, 0.0f, 1.0f };
				DrawOver(a_frames, reinterpret_cast<ID3D11RenderTargetView*>(EngineTarget(RE::RENDER_TARGETS::kFRAMEBUFFER).RTV), kCorner, a_frames.once.srv.get(), {}, nullptr);
			}
			if (update + 1 == kDrawUpdates) {
				ReadLater(a_frames, a_frames.once.texture.get(), kOnce, "a texture drawn once");
				ReadLater(a_frames, a_frames.sum.texture.get(), { kDrawUpdates, 2 * kDrawUpdates, 3 * kDrawUpdates, 0 }, "a texture drawn into in every update");
			}
			if (update < kDrawUpdates || (!a_frames.reads.empty() && update < kLastUpdate))
				return true;
			for (const auto& read : a_frames.reads)
				Expect(false, "Map", fmt::format("{} never arrived", read.name));
			return false;
		}

		void Finish()
		{
			auto& result = GetApiResult();
			std::lock_guard guard(result.lock);
			result.done = true;
			if (result.failed.empty())
				logger::info("[TEST] foreignapi: PASS ({} checks)", result.checks);
			else
				logger::error("[TEST] foreignapi: FAILED calls: {} ({} checks)", result.failed, result.checks);
		}
	}

	void Run()
	{
		{
			auto& result = GetApiResult();
			std::lock_guard guard(result.lock);
			result.done = false;
			result.checks = 0;
			result.failed.clear();
		}
		if (!RenderGraph::Engine::Native::Active() || !Tripwire::EngineDevice() || !Tripwire::EngineContext()) {
			Expect(false, "foreignapi", "it needs a native mode");
		} else {
			CheckEngineDevices();
			CheckInterfaces();
			PluginObjects objects;
			const bool made = Make(objects);
			CheckPluginDevices(objects);
			if (made)
				CheckState(objects);
			// A write to an engine texture is dropped, and the log names the plugin and the call.
			Context("CopyResource", reinterpret_cast<ID3D11Resource*>(EngineTarget(RE::RENDER_TARGETS::kFRAMEBUFFER).texture),
				static_cast<ID3D11Resource*>(objects.sampled.get()));
			GetFrames() = std::make_unique<Frames>();
			return;
		}
		Finish();
	}

	void OnGameUpdate()
	{
		auto& frames = GetFrames();
		if (!frames || UpdateFrames(*frames))
			return;
		frames.reset();
		Finish();
	}

	bool Check(std::string& a_error)
	{
		auto& result = GetApiResult();
		std::lock_guard guard(result.lock);
		if (!result.done)
			a_error = "foreignapi did not run or did not finish";
		else if (!result.failed.empty())
			a_error = "foreignapi failed: " + result.failed;
		else
			return true;
		return false;
	}
}

#else

namespace Testing::ForeignApi
{
	void Run() {}
	void OnGameUpdate() {}
	bool Check(std::string&) { return true; }
}

#endif
