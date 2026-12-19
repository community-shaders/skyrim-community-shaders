// The test command "foreigndepth": a draw another plugin would make, binding the engine's depth and colour. See ForeignDepth.h.
#include "Testing/ForeignDepth.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "Globals.h"
#	include "RenderGraph/Native/Native.h"
#	include "EnginePorts/Tripwire/ForeignDraws/EngineMirrors.h"
#	include "EnginePorts/Tripwire/Tripwire.h"

#	include <d3dcompiler.h>

#	include <algorithm>
#	include <array>
#	include <cstring>
#	include <string_view>
#	include <unordered_map>

namespace Testing::ForeignDepth
{
	namespace
	{
		namespace Tripwire = RenderGraph::Engine::Tripwire;

		/**
		 * @brief A call stub in an executable page of its own: it calls the target with up to six arguments, so the target's return
		 * address is in the stub, in no module. Tripwire then takes the caller for another plugin.
		 *   mov r11, target; sub rsp, 38h; copy arguments 5 and 6 below; call r11; add rsp, 38h; ret
		 */
		void* Stub(void* a_target)
		{
			static std::unordered_map<void*, void*> s_stubs;
			if (const auto found = s_stubs.find(a_target); found != s_stubs.end())
				return found->second;
			static std::uint8_t* s_page = nullptr;
			static std::size_t s_used = 0;
			constexpr std::size_t kPage = 4096;
			std::array<std::uint8_t, 48> code{ 0x49, 0xBB };  // mov r11, imm64
			std::memcpy(code.data() + 2, &a_target, sizeof(a_target));
			constexpr std::uint8_t kBody[] = {
				0x48,
				0x83,
				0xEC,
				0x38,  // sub rsp, 38h
				0x48,
				0x8B,
				0x44,
				0x24,
				0x60,  // mov rax, [rsp+60h]   (argument 5)
				0x48,
				0x89,
				0x44,
				0x24,
				0x20,  // mov [rsp+20h], rax
				0x48,
				0x8B,
				0x44,
				0x24,
				0x68,  // mov rax, [rsp+68h]   (argument 6)
				0x48,
				0x89,
				0x44,
				0x24,
				0x28,  // mov [rsp+28h], rax
				0x41,
				0xFF,
				0xD3,  // call r11
				0x48,
				0x83,
				0xC4,
				0x38,  // add rsp, 38h
				0xC3,  // ret
			};
			std::memcpy(code.data() + 10, kBody, sizeof(kBody));
			constexpr std::size_t kStubSize = 10 + sizeof(kBody);
			if (!s_page || s_used + 64 > kPage) {
				s_page = static_cast<std::uint8_t*>(::VirtualAlloc(nullptr, kPage, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
				s_used = 0;
				if (!s_page)
					return nullptr;
			}
			auto* stub = s_page + s_used;
			std::memcpy(stub, code.data(), kStubSize);
			s_used += 64;
			::FlushInstructionCache(::GetCurrentProcess(), stub, kStubSize);
			s_stubs.emplace(a_target, stub);
			return stub;
		}

		/** @brief a_object's method a_name (its vtable slot by Tripwire's names), called through a stub. */
		template <class Fn>
		Fn Foreign(void* a_object, Tripwire::Kind a_kind, std::string_view a_name)
		{
			const auto names = Tripwire::SlotNames(a_kind);
			const auto found = std::ranges::find_if(names, [&](const char* a_slot) { return a_name == a_slot; });
			if (found == names.end())
				return nullptr;
			auto** vtable = *static_cast<void***>(a_object);
			return reinterpret_cast<Fn>(Stub(vtable[found - names.begin()]));
		}

		struct State
		{
			std::uint32_t left = 0;
			bool made = false, failed = false;
			ID3D11VertexShader* vs = nullptr;  // the side device's (made through the engine's device from outside CS)
			ID3D11PixelShader* ps = nullptr;
			ID3D11BlendState* blend = nullptr;
			std::uint64_t draws = 0, copiesAtStart = 0;
		} g_state;

		constexpr std::string_view kSource = R"(
Texture2D<float> Depth : register(t0);
Texture2D<float4> Color : register(t1);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VSMain(uint id : SV_VertexID)
{
	V o;
	float2 uv = float2((id << 1) & 2, id & 2);
	o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	o.uv = uv;
	return o;
}
float4 PSMain(V i) : SV_Target
{
	uint w, h;
	if (i.uv.x < 0.25 && i.uv.y < 0.25) {
		Color.GetDimensions(w, h);
		return float4(saturate(Color.Load(int3(i.uv * 4.0 * float2(w, h), 0)).rgb), 1.0);
	}
	Depth.GetDimensions(w, h);
	float d = Depth.Load(int3(i.uv * float2(w, h), 0));
	return d > 0.0 && d < 0.99999 ? float4(0.0, 0.8, 0.0, 0.5) : float4(0.0, 0.0, 0.0, 0.0);
}
)";

		/**
		 * @brief The render target views another plugin makes of engine targets, as a loading-screen plugin makes one of the texture
		 * behind kFRAMEBUFFER's shader resource view: the texture from the view's GetResource, the view from the engine's device. A
		 * native target's handle wraps another handle, and the side device must get null for it (E_INVALIDARG), never a handle.
		 */
		void ProbeEngineViews()
		{
			// The engine's device, as plugins take it: a handle in both graph modes, where CS's own is DXVK's in guest mode.
			auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
			auto* device = renderer ? reinterpret_cast<ID3D11Device*>(renderer->GetRuntimeData().forwarder) : nullptr;
			using CreateRTV = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**);
			const auto createRTV = device ? Foreign<CreateRTV>(device, Tripwire::Kind::Device, "CreateRenderTargetView") : nullptr;
			if (!renderer || !createRTV)
				return;
			for (const auto target : { RE::RENDER_TARGETS::kFRAMEBUFFER, RE::RENDER_TARGETS::kMAIN }) {
				auto* view = REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[target].SRV);
				winrt::com_ptr<ID3D11Resource> resource;
				if (view)
					view->GetResource(resource.put());
				const auto texture = resource.try_as<ID3D11Texture2D>();
				if (!texture)
					continue;
				winrt::com_ptr<ID3D11RenderTargetView> rtv;
				const HRESULT result = createRTV(device, texture.get(), nullptr, rtv.put());
				logger::info("[TEST] foreigndepth: another plugin's render target view of \"{}\": hr {:#x}, view {}", Tripwire::Describe(texture.get()).name,
					static_cast<std::uint32_t>(result), fmt::ptr(rtv.get()));
			}
		}

		/** @brief The shaders and the blend, made on the engine's device from outside CS: the side device's in native mode. */
		bool Make()
		{
			auto* device = globals::d3d::device;
			if (!device)
				return false;
			winrt::com_ptr<ID3DBlob> vsBlob, psBlob, errors;
			if (FAILED(D3DCompile(kSource.data(), kSource.size(), "ForeignDepth.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, vsBlob.put(), errors.put())) ||
				FAILED(D3DCompile(kSource.data(), kSource.size(), "ForeignDepth.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, psBlob.put(), errors.put()))) {
				logger::error("[TEST] foreigndepth: the shaders did not compile");
				return false;
			}
			using CreateVS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
			using CreatePS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
			using CreateBlend = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BLEND_DESC*, ID3D11BlendState**);
			const auto createVS = Foreign<CreateVS>(device, Tripwire::Kind::Device, "CreateVertexShader");
			const auto createPS = Foreign<CreatePS>(device, Tripwire::Kind::Device, "CreatePixelShader");
			const auto createBlend = Foreign<CreateBlend>(device, Tripwire::Kind::Device, "CreateBlendState");
			D3D11_BLEND_DESC blend{};
			auto& target = blend.RenderTarget[0];
			target.BlendEnable = TRUE;
			target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
			target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
			target.BlendOp = D3D11_BLEND_OP_ADD;
			target.SrcBlendAlpha = D3D11_BLEND_ONE;
			target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
			target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			if (!createVS || !createPS || !createBlend || FAILED(createVS(device, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_state.vs)) ||
				FAILED(createPS(device, psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_state.ps)) ||
				FAILED(createBlend(device, &blend, &g_state.blend))) {
				logger::error("[TEST] foreigndepth: the shaders or the blend could not be made on the engine's device");
				return false;
			}
			logger::info("[TEST] foreigndepth: shaders made on the engine's device from outside CS (vertex {}, pixel {}; handles: {}, {})", fmt::ptr(g_state.vs),
				fmt::ptr(g_state.ps), Tripwire::IsHandle(g_state.vs), Tripwire::IsHandle(g_state.ps));
			ProbeEngineViews();
			return true;
		}

		void Draw()
		{
			auto* context = globals::d3d::context;
			auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
			if (!context || !renderer)
				return;
			auto* depth = REX::W32::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
			auto* color = REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].SRV);
			using Topology = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY);
			using Layout = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11InputLayout*);
			using SetVS = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT);
			using SetPS = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
			using SetViews = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
			using SetBlend = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT);
			using SetDepthState = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT);
			using SetRaster = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RasterizerState*);
			using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
			constexpr auto kContext = Tripwire::Kind::DeviceContext;
			const auto topology = Foreign<Topology>(context, kContext, "IASetPrimitiveTopology");
			const auto layout = Foreign<Layout>(context, kContext, "IASetInputLayout");
			const auto setVS = Foreign<SetVS>(context, kContext, "VSSetShader");
			const auto setPS = Foreign<SetPS>(context, kContext, "PSSetShader");
			const auto setViews = Foreign<SetViews>(context, kContext, "PSSetShaderResources");
			const auto setBlend = Foreign<SetBlend>(context, kContext, "OMSetBlendState");
			const auto setDepthState = Foreign<SetDepthState>(context, kContext, "OMSetDepthStencilState");
			const auto setRaster = Foreign<SetRaster>(context, kContext, "RSSetState");
			const auto draw = Foreign<DrawFn>(context, kContext, "Draw");
			if (!topology || !layout || !setVS || !setPS || !setViews || !setBlend || !setDepthState || !setRaster || !draw) {
				logger::error("[TEST] foreigndepth: a context method was not found in Tripwire's slot names");
				g_state.failed = true;
				return;
			}
			// The list starts on the overlay target over its whole extent (ForeignDraws).
			topology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			layout(context, nullptr);
			setVS(context, g_state.vs, nullptr, 0);
			setPS(context, g_state.ps, nullptr, 0);
			ID3D11ShaderResourceView* views[] = { depth, color };
			setViews(context, 0, 2, views);
			setBlend(context, g_state.blend, nullptr, 0xffffffffu);
			setDepthState(context, nullptr, 0);
			setRaster(context, nullptr);
			draw(context, 3, 0);
			ID3D11ShaderResourceView* none[] = { nullptr, nullptr };
			setViews(context, 0, 2, none);
			++g_state.draws;
		}
	}

	void Start(std::uint32_t a_updates)
	{
		g_state.left = a_updates;
		g_state.copiesAtStart = RenderGraph::Engine::Tripwire::ForeignDraws::EngineMirrors::Copies();
		logger::info("[TEST] foreigndepth: drawing with the engine's depth and colour for {} updates", a_updates);
	}

	void OnGameUpdate()
	{
		if (!g_state.left || g_state.failed)
			return;
		--g_state.left;
		if (!g_state.made) {
			g_state.made = true;
			g_state.failed = !Make();
			if (g_state.failed)
				return;
		}
		Draw();
	}

	bool Check(std::string& a_error)
	{
		const auto copies = RenderGraph::Engine::Tripwire::ForeignDraws::EngineMirrors::Copies() - g_state.copiesAtStart;
		logger::info("[TEST] foreigndepth: {} draws, {} engine texture copies for the side device", g_state.draws, copies);
		if (!g_state.draws) {
			a_error = "foreigndepth drew nothing";
			return false;
		}
		if (RenderGraph::Engine::Native::Active() && !copies) {
			logger::error("[TEST] foreigndepth: the side device read no engine texture");
			a_error = "no engine texture copy for the side device";
			return false;
		}
		return true;
	}
}

#else

namespace Testing::ForeignDepth
{
	void Start(std::uint32_t) {}
	void OnGameUpdate() {}
	bool Check(std::string&) { return true; }
}

#endif
