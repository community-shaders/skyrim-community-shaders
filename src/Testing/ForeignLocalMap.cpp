// The test command "localmapplugin": a minimap plugin's local maps, read back. See ForeignLocalMap.h.
#include "Testing/ForeignLocalMap.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "EnginePorts/Tripwire/GuestDevice.h"
#	include "EnginePorts/Tripwire/Tripwire.h"
#	include "Features/DrawcallLimitFix.h"
#	include "Globals.h"
#	include "RenderGraph/Native/Native.h"
#	include "Testing/ForeignCall.h"
#	include "Testing/ForeignScene.h"

#	include <RE/L/LocalMapMenu.h>

#	include <d3d11_4.h>
#	include <d3dcompiler.h>

#	include <algorithm>
#	include <array>
#	include <cmath>
#	include <cstring>
#	include <string_view>
#	include <vector>

namespace Testing::ForeignLocalMap
{
	namespace
	{
		namespace Tripwire = RenderGraph::Engine::Tripwire;
		using Testing::ForeignCall::Foreign;
		using Testing::ForeignCall::Stub;

		// The plugin's texture: kGrid by kGrid samples of the depth, and right of them as many of the map.
		constexpr UINT kGrid = 64;
		constexpr std::size_t kSamples = std::size_t(kGrid) * kGrid;
		// The share of the depth's samples that must stay the same. What moves in the wind changes a few.
		constexpr float kSameDepth = 0.8f;
		// The share of the map's samples that must not be black. An undrawn map is black everywhere.
		constexpr float kDrawnMap = 0.05f;

		/** @brief The engine's targets, as a plugin takes them. */
		RE::BSGraphics::Renderer* EngineRenderer()
		{
			return RE::BSGraphics::Renderer::GetSingleton();  // engine-read: a test command's task on the game thread
		}

		constexpr std::string_view kSource = R"(
Texture2D<float> Depth : register(t0);
Texture2D<float4> Map : register(t1);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VSMain(uint id : SV_VertexID)
{
	V o;
	o.uv = float2((id << 1) & 2, id & 2);
	o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	return o;
}
float4 PSRead(V i) : SV_Target
{
	uint w, h;
	if (i.uv.x < 0.5) {
		Depth.GetDimensions(w, h);
		return Depth.Load(int3(i.uv * float2(2.0, 1.0) * float2(w, h), 0)).xxxx;
	}
	Map.GetDimensions(w, h);
	return Map.Load(int3((i.uv - float2(0.5, 0.0)) * float2(2.0, 1.0) * float2(w, h), 0));
}
float4 PSShow(V i) : SV_Target
{
	uint w, h;
	Map.GetDimensions(w, h);
	return float4(Map.Load(int3(i.uv * float2(w, h), 0)).rgb, 1.0);
}
)";

		struct Read
		{
			winrt::com_ptr<ID3D11Texture2D> staging;
			bool pending = false;
			bool map = false;       // the map was drawn when the copy was asked for
			bool baseline = false;  // before the first map
		};

		struct State
		{
			bool running = false, made = false;
			std::string failed;  // why the plugin gave up
			std::uint32_t left = 0;
			std::uint64_t askedAtStart = 0, drawnAtStart = 0;
			winrt::com_ptr<ID3D11VertexShader> vs;
			winrt::com_ptr<ID3D11PixelShader> read, show;
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11RenderTargetView> target;
			std::array<Read, 32> reads;
			std::vector<float> depth;  // the scene's, before the first map
			std::uint64_t depthReads = 0, depthWrong = 0, mapReads = 0, mapEmpty = 0, skipped = 0;
			float leastSame = 1.0f, leastDrawn = 1.0f;
		};
		State& S()
		{
			// Never destroyed: a run that ends early leaves D3D11 objects no device may be there for.
			static auto* s_state = new State;
			return *s_state;
		}

		void Fail(std::string a_why)
		{
			logger::error("[TEST] localmapplugin: {}", a_why);
			if (S().failed.empty())
				S().failed = std::move(a_why);
		}

		/** @brief A context method called as a plugin's. The arguments go as they are given, so each must have its parameter's size. */
		template <class... A>
		void Context(std::string_view a_name, A... a_arguments)
		{
			auto* const context = Tripwire::EngineContext();
			const auto method = Foreign<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, A...)>(context, Tripwire::Kind::DeviceContext, a_name);
			if (!method)
				return Fail(fmt::format("no method {} in Tripwire's slot names", a_name));
			method(context, a_arguments...);
		}

		/** @brief A device method called as a plugin's, which makes an object. */
		template <class T, class... A>
		winrt::com_ptr<T> Create(std::string_view a_name, A... a_arguments)
		{
			winrt::com_ptr<T> out;
			auto* const device = Tripwire::EngineDevice();
			const auto method = Foreign<HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, A..., T**)>(device, Tripwire::Kind::Device, a_name);
			if (!method || FAILED(method(device, a_arguments..., out.put())) || !out)
				Fail(fmt::format("{} failed", a_name));
			return out;
		}

		winrt::com_ptr<ID3DBlob> Compile(const char* a_entry, const char* a_target)
		{
			winrt::com_ptr<ID3DBlob> blob, errors;
			if (FAILED(D3DCompile(kSource.data(), kSource.size(), "ForeignLocalMap.hlsl", nullptr, nullptr, a_entry, a_target, 0, 0, blob.put(), errors.put())))
				Fail(fmt::format("{} did not compile: {}", a_entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no message"));
			return blob;
		}

		bool Make()
		{
			auto& s = S();
			const auto vs = Compile("VSMain", "vs_5_0"), read = Compile("PSRead", "ps_5_0"), show = Compile("PSShow", "ps_5_0");
			if (!vs || !read || !show)
				return false;
			constexpr ID3D11ClassLinkage* kNoLinkage = nullptr;
			constexpr const D3D11_SUBRESOURCE_DATA* kNoData = nullptr;
			const auto pixel = [&](ID3DBlob* a_code) {
				return Create<ID3D11PixelShader>("CreatePixelShader", static_cast<const void*>(a_code->GetBufferPointer()), a_code->GetBufferSize(), kNoLinkage);
			};
			s.vs = Create<ID3D11VertexShader>("CreateVertexShader", static_cast<const void*>(vs->GetBufferPointer()), vs->GetBufferSize(), kNoLinkage);
			s.read = pixel(read.get());
			s.show = pixel(show.get());
			D3D11_TEXTURE2D_DESC desc{ 2 * kGrid, kGrid, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
			s.texture = Create<ID3D11Texture2D>("CreateTexture2D", static_cast<const D3D11_TEXTURE2D_DESC*>(&desc), kNoData);
			if (!s.texture)
				return false;
			s.target = Create<ID3D11RenderTargetView>("CreateRenderTargetView", static_cast<ID3D11Resource*>(s.texture.get()), static_cast<const D3D11_RENDER_TARGET_VIEW_DESC*>(nullptr));
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (auto& slot : s.reads)
				slot.staging = Create<ID3D11Texture2D>("CreateTexture2D", static_cast<const D3D11_TEXTURE2D_DESC*>(&desc), kNoData);
			return s.failed.empty();
		}

		std::uint64_t Drawn() { return DrawcallLimitFix::GetPluginLocalMaps().drawn - S().drawnAtStart; }
		std::uint64_t Asked() { return DrawcallLimitFix::GetPluginLocalMaps().asked - S().askedAtStart; }

		void DrawOver(ID3D11RenderTargetView* a_target, const D3D11_VIEWPORT& a_viewport, ID3D11PixelShader* a_shader, ID3D11ShaderResourceView* a_depth,
			ID3D11ShaderResourceView* a_map)
		{
			Context("OMSetRenderTargets", 1u, static_cast<ID3D11RenderTargetView* const*>(&a_target), static_cast<ID3D11DepthStencilView*>(nullptr));
			ID3D11ShaderResourceView* const views[]{ a_depth, a_map };
			Context("PSSetShaderResources", 0u, 2u, static_cast<ID3D11ShaderResourceView* const*>(views));
			Context("RSSetViewports", 1u, &a_viewport);
			Context("RSSetState", static_cast<ID3D11RasterizerState*>(nullptr));
			Context("OMSetBlendState", static_cast<ID3D11BlendState*>(nullptr), static_cast<const float*>(nullptr), 0xffffffffu);
			Context("OMSetDepthStencilState", static_cast<ID3D11DepthStencilState*>(nullptr), 0u);
			Context("IASetInputLayout", static_cast<ID3D11InputLayout*>(nullptr));
			Context("IASetPrimitiveTopology", D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			Context("VSSetShader", S().vs.get(), static_cast<ID3D11ClassInstance* const*>(nullptr), 0u);
			Context("PSSetShader", a_shader, static_cast<ID3D11ClassInstance* const*>(nullptr), 0u);
			Context("Draw", 3u, 0u);
			ID3D11ShaderResourceView* const none[]{ nullptr, nullptr };
			Context("PSSetShaderResources", 0u, 2u, static_cast<ID3D11ShaderResourceView* const*>(none));
		}

		/** @brief This update's draws: the samples with their copy, and the map on the screen so a shot shows it. */
		void Draw()
		{
			auto& s = S();
			auto* const renderer = EngineRenderer();
			auto& targets = renderer->GetRuntimeData().renderTargets;
			auto* depth = REX::W32::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
			// Bound only once a map is drawn: a bind asks for the target's memory, which the plugin's one request must bring by itself.
			const bool drawn = Drawn() != 0;
			auto* map = drawn ? REX::W32::AsReal(targets[RE::RENDER_TARGETS::kLOCAL_MAP].SRV) : nullptr;
			const auto free = std::ranges::find_if(s.reads, [](const Read& a_read) { return !a_read.pending; });
			if (free == s.reads.end())
				++s.skipped;
			else {
				constexpr D3D11_VIEWPORT kWhole{ 0.0f, 0.0f, 2.0f * kGrid, static_cast<float>(kGrid), 0.0f, 1.0f };
				DrawOver(s.target.get(), kWhole, s.read.get(), depth, map);
				Context("CopyResource", static_cast<ID3D11Resource*>(free->staging.get()), static_cast<ID3D11Resource*>(s.texture.get()));
				free->pending = true;
				free->map = drawn;
				free->baseline = Asked() == 0;
			}
			if (map) {
				constexpr D3D11_VIEWPORT kCorner{ 32.0f, 32.0f, 512.0f, 512.0f, 0.0f, 1.0f };
				DrawOver(REX::W32::AsReal(targets[RE::RENDER_TARGETS::kFRAMEBUFFER].RTV), kCorner, s.show.get(), nullptr, map);
			}
		}

		/** @brief The share of the samples whose depth is the baseline's, to a tenth of the distance. */
		float SameDepth(const std::vector<float>& a_baseline, const std::vector<float>& a_read)
		{
			std::size_t same = 0;
			for (std::size_t i = 0; i < kSamples; ++i)
				// 1 - depth is near over distance.
				same += std::abs(a_read[i] - a_baseline[i]) <= 0.1f * (1.0f - a_baseline[i]) + 1e-6f;
			return static_cast<float>(same) / static_cast<float>(kSamples);
		}

		void Judge(const Read& a_read, const D3D11_MAPPED_SUBRESOURCE& a_mapped)
		{
			auto& s = S();
			std::vector<float> depth(kSamples);
			std::size_t lit = 0;
			for (std::size_t i = 0; i < kSamples; ++i) {
				const auto* row = static_cast<const std::uint8_t*>(a_mapped.pData) + (i / kGrid) * a_mapped.RowPitch;
				std::array<float, 4> texel;
				std::memcpy(texel.data(), row + (i % kGrid) * sizeof(texel), sizeof(texel));
				depth[i] = texel[0];
				std::memcpy(texel.data(), row + (kGrid + i % kGrid) * sizeof(texel), sizeof(texel));
				lit += std::max({ texel[0], texel[1], texel[2] }) > 0.02f;
			}
			if (a_read.baseline) {
				// A depth without the world in it could not tell a map from the scene.
				const auto world = std::ranges::count_if(depth, [](float a_depth) { return a_depth > 0.0f && a_depth < 0.99999f; });
				if (s.depth.empty() && static_cast<std::size_t>(world) >= kSamples / 10)
					s.depth = std::move(depth);
				return;
			}
			const float same = SameDepth(s.depth, depth);
			++s.depthReads;
			s.leastSame = std::min(s.leastSame, same);
			if (same < kSameDepth && s.depthWrong++ == 0)
				logger::error("[TEST] localmapplugin: the main depth is not the scene's: {:.1f}% of its samples are as before the first map", same * 100.0f);
			if (!a_read.map)
				return;
			const float drawn = static_cast<float>(lit) / static_cast<float>(kSamples);
			++s.mapReads;
			s.leastDrawn = std::min(s.leastDrawn, drawn);
			if (drawn < kDrawnMap && s.mapEmpty++ == 0)
				logger::error("[TEST] localmapplugin: the map is empty: {:.1f}% of its samples are not black", drawn * 100.0f);
		}

		void ReadArrived()
		{
			using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
			auto* const context = Tripwire::EngineContext();
			const auto map = Foreign<MapFn>(context, Tripwire::Kind::DeviceContext, "Map");
			if (!map)
				return Fail("no method Map in Tripwire's slot names");
			for (auto& read : S().reads) {
				if (!read.pending)
					continue;
				D3D11_MAPPED_SUBRESOURCE mapped{};
				const HRESULT result = map(context, read.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
				if (result == DXGI_ERROR_WAS_STILL_DRAWING)
					continue;
				read.pending = false;
				if (FAILED(result) || !mapped.pData) {
					Fail(fmt::format("a read of the samples gives {:#x}", static_cast<std::uint32_t>(result)));
					continue;
				}
				Judge(read, mapped);
				Context("Unmap", static_cast<ID3D11Resource*>(read.staging.get()), 0u);
			}
		}

		/** @brief HUDMenu::PreDisplay: one map, then none until it is drawn, then one in each display. */
		void HudDisplay()
		{
			auto& s = S();
			if (!s.running || !s.failed.empty() || s.depth.empty())
				return;
			if (Asked() != 0) {
				if (Drawn() == 0 || s.left == 0)
					return;
				--s.left;
			}
			auto* map = ForeignScene::PlacedLocalMap();
			if (!map)
				return Fail("the plugin's local map could not be made");
			static REL::Relocation<void (*)(void*)> render{ RELOCATION_ID(16094, 16335) };
			reinterpret_cast<void (*)(void*)>(Stub(reinterpret_cast<void*>(render.address())))(&map->localCullingProcess);
			if (Asked() == 0)
				Fail("CS did not take the plugin's call of LocalMapRenderer::Render");
		}
	}

	void Start(std::uint32_t a_maps)
	{
		auto& s = S();
		if (!RenderGraph::Engine::Native::Active() || !Tripwire::EngineDevice() || !Tripwire::EngineContext())
			return Fail("it needs a native mode");
		const auto costs = DrawcallLimitFix::GetPluginLocalMaps();
		s.askedAtStart = costs.asked;
		s.drawnAtStart = costs.drawn;
		s.left = a_maps;
		s.running = true;
		ForeignScene::SetHudDisplay(&HudDisplay);
		logger::info("[TEST] localmapplugin: asking for one map, then {} more", a_maps);
	}

	void OnGameUpdate()
	{
		auto& s = S();
		if (!s.running || !s.failed.empty())
			return;
		if (!std::exchange(s.made, true) && !Make())
			return;
		ReadArrived();
		Draw();
	}

	bool Check(std::string& a_error)
	{
		const auto& s = S();
		const auto costs = DrawcallLimitFix::GetPluginLocalMaps();
		const auto asked = Asked(), drawn = Drawn();
		logger::info("[TEST] localmapplugin: {} maps asked for, {} drawn; {} depth reads, at least {:.1f}% as before the first map; {} map reads, at least {:.1f}% not black; {} updates without a free read",
			asked, drawn, s.depthReads, s.leastSame * 100.0f, s.mapReads, s.leastDrawn * 100.0f, s.skipped);
		if (costs.drawn)
			logger::info("[TEST] localmapplugin: a map took {} us on the game thread and {} us on the render thread on average", costs.gameUs / costs.drawn,
				costs.renderUs / costs.drawn);
		if (!s.failed.empty())
			a_error = "localmapplugin: " + s.failed;
		else if (s.depth.empty())
			a_error = "localmapplugin read no scene depth before the first map";
		else if (!drawn)
			a_error = fmt::format("localmapplugin: none of {} maps was drawn", asked);
		else if (!s.depthReads || !s.mapReads)
			a_error = "localmapplugin read nothing back after the first map";
		else if (s.mapEmpty)
			a_error = fmt::format("localmapplugin: {} of {} maps read were empty", s.mapEmpty, s.mapReads);
		else if (s.depthWrong)
			a_error = fmt::format("localmapplugin: {} of {} depths read were not the scene's", s.depthWrong, s.depthReads);
		else
			return true;
		return false;
	}
}

#else

namespace Testing::ForeignLocalMap
{
	void Start(std::uint32_t) {}
	void OnGameUpdate() {}
	bool Check(std::string&) { return true; }
}

#endif
