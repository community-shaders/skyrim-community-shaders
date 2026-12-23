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
		}
		auto& result = GetApiResult();
		std::lock_guard guard(result.lock);
		result.done = true;
		if (result.failed.empty())
			logger::info("[TEST] foreignapi: PASS ({} checks)", result.checks);
		else
			logger::error("[TEST] foreignapi: FAILED calls: {} ({} checks)", result.failed, result.checks);
	}

	bool Check(std::string& a_error)
	{
		auto& result = GetApiResult();
		std::lock_guard guard(result.lock);
		if (!result.done)
			a_error = "foreignapi did not run";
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
	bool Check(std::string&) { return true; }
}

#endif
