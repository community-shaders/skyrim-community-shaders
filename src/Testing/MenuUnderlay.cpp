// CS_TEST_MENU_UNDERLAY: a plugin's draw under the main menu's movie. See MenuUnderlay.h.
#include "Testing/MenuUnderlay.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "EnginePorts/Tripwire/Tripwire.h"
#	include "Testing/ForeignCall.h"
#	include "Utils/Switches.h"

#	include <d3dcompiler.h>

#	include <atomic>
#	include <cstdint>
#	include <string_view>

namespace Testing::MenuUnderlay
{
	namespace
	{
		namespace Tripwire = RenderGraph::Engine::Tripwire;
		using Testing::ForeignCall::Foreign;

		using PostDisplayFn = void (*)(RE::IMenu*);

		struct UnderlayState
		{
			PostDisplayFn original = nullptr;
			bool made = false, failed = false;
			ID3D11VertexShader* vs = nullptr;  // made through the engine's device from outside CS: the side device's in native mode
			ID3D11PixelShader* ps = nullptr;
			std::atomic<std::uint64_t> draws{ 0 };
		} g_underlay;

		constexpr std::string_view kUnderlaySource = R"(
float4 VSMain(uint id : SV_VertexID) : SV_Position
{
	float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float4 PSMain() : SV_Target
{
	return float4(1.0, 0.0, 1.0, 1.0);
}
)";

		/** @brief The engine's device and context, as other plugins take them: handles in both graph modes. */
		ID3D11Device* EngineDevice()
		{
			auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
			return renderer ? reinterpret_cast<ID3D11Device*>(renderer->GetRuntimeData().forwarder) : nullptr;
		}

		ID3D11DeviceContext* EngineContext()
		{
			auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
			return renderer ? reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context) : nullptr;
		}

		bool MakeShaders()
		{
			auto* device = EngineDevice();
			if (!device)
				return false;
			winrt::com_ptr<ID3DBlob> vsBlob, psBlob, errors;
			if (FAILED(D3DCompile(kUnderlaySource.data(), kUnderlaySource.size(), "MenuUnderlay.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, vsBlob.put(),
					errors.put())) ||
				FAILED(D3DCompile(kUnderlaySource.data(), kUnderlaySource.size(), "MenuUnderlay.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, psBlob.put(),
					errors.put()))) {
				logger::error("[TEST] menu underlay: the shaders did not compile");
				return false;
			}
			using CreateVS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
			using CreatePS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
			const auto createVS = Foreign<CreateVS>(device, Tripwire::Kind::Device, "CreateVertexShader");
			const auto createPS = Foreign<CreatePS>(device, Tripwire::Kind::Device, "CreatePixelShader");
			if (!createVS || !createPS || FAILED(createVS(device, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_underlay.vs)) ||
				FAILED(createPS(device, psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_underlay.ps))) {
				logger::error("[TEST] menu underlay: the shaders could not be made on the engine's device");
				return false;
			}
			return true;
		}

		/** @brief The full-screen magenta triangle, opaque, on whatever target the engine's context has bound. */
		void DrawUnderlay()
		{
			auto* context = EngineContext();
			if (!context)
				return;
			using Topology = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY);
			using Layout = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11InputLayout*);
			using SetVS = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT);
			using SetPS = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
			using SetBlend = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT);
			using SetDepthState = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT);
			using SetRaster = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RasterizerState*);
			using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
			constexpr auto kContext = Tripwire::Kind::DeviceContext;
			const auto topology = Foreign<Topology>(context, kContext, "IASetPrimitiveTopology");
			const auto layout = Foreign<Layout>(context, kContext, "IASetInputLayout");
			const auto setVS = Foreign<SetVS>(context, kContext, "VSSetShader");
			const auto setPS = Foreign<SetPS>(context, kContext, "PSSetShader");
			const auto setBlend = Foreign<SetBlend>(context, kContext, "OMSetBlendState");
			const auto setDepthState = Foreign<SetDepthState>(context, kContext, "OMSetDepthStencilState");
			const auto setRaster = Foreign<SetRaster>(context, kContext, "RSSetState");
			const auto draw = Foreign<DrawFn>(context, kContext, "Draw");
			if (!topology || !layout || !setVS || !setPS || !setBlend || !setDepthState || !setRaster || !draw) {
				logger::error("[TEST] menu underlay: a context method was not found in Tripwire's slot names");
				g_underlay.failed = true;
				return;
			}
			topology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			layout(context, nullptr);
			setVS(context, g_underlay.vs, nullptr, 0);
			setPS(context, g_underlay.ps, nullptr, 0);
			setBlend(context, nullptr, nullptr, 0xffffffffu);
			setDepthState(context, nullptr, 0);
			setRaster(context, nullptr);
			draw(context, 3, 0);
			if (g_underlay.draws.fetch_add(1, std::memory_order_relaxed) == 0)
				logger::info("[TEST] menu underlay: first magenta draw under the main menu's movie");
		}

		/** @brief MainMenu::PostDisplay, reached through a stub in no module: the draw, then the menu's own display over it. */
		void PostDisplay(RE::IMenu* a_menu)
		{
			if (!g_underlay.made) {
				g_underlay.made = true;
				g_underlay.failed = !MakeShaders();
			}
			if (!g_underlay.failed)
				DrawUnderlay();
			g_underlay.original(a_menu);
		}
	}

	void Install()
	{
		if (!::Switches::On("CS_TEST_MENU_UNDERLAY") || REL::Module::IsVR())
			return;
		auto* stub = ForeignCall::Stub(reinterpret_cast<void*>(&PostDisplay));
		if (!stub) {
			logger::error("[TEST] menu underlay: no page for the hook's stub");
			return;
		}
		REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_MainMenu[0] };
		g_underlay.original = reinterpret_cast<PostDisplayFn>(vtable.write_vfunc(6, reinterpret_cast<std::uintptr_t>(stub)));
		logger::info("[TEST] menu underlay: MainMenu::PostDisplay hooked through a stub in no module; it draws magenta before the menu's movie");
	}
}

#else

namespace Testing::MenuUnderlay
{
	void Install() {}
}

#endif
