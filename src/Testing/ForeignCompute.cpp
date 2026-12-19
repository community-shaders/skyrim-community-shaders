// The test command "foreigncompute": compute work another plugin would make and read back. See ForeignCompute.h.
#include "Testing/ForeignCompute.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "EnginePorts/Tripwire/Tripwire.h"
#	include "Globals.h"
#	include "Testing/ForeignCall.h"

#	include <d3dcompiler.h>

#	include <array>
#	include <string_view>

namespace Testing::ForeignCompute
{
	namespace
	{
		namespace Tripwire = RenderGraph::Engine::Tripwire;
		using Testing::ForeignCall::Foreign;

		constexpr std::size_t kStaging = 8;

		struct State
		{
			std::uint32_t left = 0;
			bool made = false, failed = false;
			ID3D11ComputeShader* shader = nullptr;
			ID3D11Buffer* counter = nullptr;
			ID3D11UnorderedAccessView* view = nullptr;
			std::array<ID3D11Buffer*, kStaging> staging{};
			std::array<bool, kStaging> pending{};
			std::size_t next = 0;
			std::uint64_t dispatches = 0, results = 0, lastValue = 0, skips = 0, repeats = 0, updatesWithout = 0;
			std::array<std::uint64_t, 4> lags{};  // results by how many updates after their dispatch they were read: 1, 2, 3, more
		} g_state;

		constexpr std::string_view kSource = R"(
RWByteAddressBuffer Counter : register(u0);
[numthreads(1, 1, 1)]
void CSMain()
{
	Counter.Store(0, Counter.Load(0) + 1);
}
)";

		/** @brief The shader, the counter, its view and the staging buffers, made on the engine's device from outside CS. */
		bool Make()
		{
			auto* device = globals::d3d::device;
			if (!device)
				return false;
			winrt::com_ptr<ID3DBlob> blob, errors;
			if (FAILED(D3DCompile(kSource.data(), kSource.size(), "ForeignCompute.hlsl", nullptr, nullptr, "CSMain", "cs_5_0", 0, 0, blob.put(), errors.put()))) {
				logger::error("[TEST] foreigncompute: the shader did not compile");
				return false;
			}
			using CreateCS = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**);
			using CreateBuffer = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
			using CreateUAV = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*, ID3D11UnorderedAccessView**);
			const auto createCS = Foreign<CreateCS>(device, Tripwire::Kind::Device, "CreateComputeShader");
			const auto createBuffer = Foreign<CreateBuffer>(device, Tripwire::Kind::Device, "CreateBuffer");
			const auto createUAV = Foreign<CreateUAV>(device, Tripwire::Kind::Device, "CreateUnorderedAccessView");
			if (!createCS || !createBuffer || !createUAV)
				return false;
			D3D11_BUFFER_DESC desc{ 16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0 };
			const std::array<std::uint32_t, 4> zero{};
			const D3D11_SUBRESOURCE_DATA data{ zero.data(), 0, 0 };
			D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
			viewDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			viewDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			viewDesc.Buffer = { 0, 4, D3D11_BUFFER_UAV_FLAG_RAW };
			if (FAILED(createCS(device, blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_state.shader)) ||
				FAILED(createBuffer(device, &desc, &data, &g_state.counter)) || FAILED(createUAV(device, g_state.counter, &viewDesc, &g_state.view)))
				return false;
			const D3D11_BUFFER_DESC stagingDesc{ 16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			for (auto& buffer : g_state.staging)
				if (FAILED(createBuffer(device, &stagingDesc, nullptr, &buffer)))
					return false;
			logger::info("[TEST] foreigncompute: made on the engine's device from outside CS (shader handle: {})", Tripwire::IsHandle(g_state.shader));
			return true;
		}

		/** @brief Reads each copy that has finished, oldest first, without waiting. */
		void Poll()
		{
			auto* context = globals::d3d::context;
			using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
			using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
			const auto map = Foreign<MapFn>(context, Tripwire::Kind::DeviceContext, "Map");
			const auto unmap = Foreign<UnmapFn>(context, Tripwire::Kind::DeviceContext, "Unmap");
			if (!map || !unmap)
				return;
			bool read = false;
			for (std::size_t i = 0; i < kStaging; ++i) {
				const auto slot = (g_state.next + i) % kStaging;
				if (!g_state.pending[slot])
					continue;
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (map(context, g_state.staging[slot], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK)
					break;
				const std::uint64_t value = *static_cast<const std::uint32_t*>(mapped.pData);
				unmap(context, g_state.staging[slot], 0);
				g_state.pending[slot] = false;
				if (g_state.results) {
					g_state.skips += value > g_state.lastValue + 1;
					g_state.repeats += value <= g_state.lastValue;
				}
				g_state.lastValue = value;
				const auto lag = value <= g_state.dispatches ? g_state.dispatches + 1 - value : 1;  // dispatch number value ran in update value
				++g_state.lags[std::min<std::uint64_t>(lag, 4) - 1];
				++g_state.results;
				read = true;
			}
			g_state.updatesWithout += !read && g_state.dispatches >= kStaging;
		}

		void Dispatch()
		{
			auto* context = globals::d3d::context;
			using SetCS = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11ComputeShader*, ID3D11ClassInstance* const*, UINT);
			using SetUAVs = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
			using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
			using CopyFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
			constexpr auto kContext = Tripwire::Kind::DeviceContext;
			const auto setCS = Foreign<SetCS>(context, kContext, "CSSetShader");
			const auto setUAVs = Foreign<SetUAVs>(context, kContext, "CSSetUnorderedAccessViews");
			const auto dispatch = Foreign<DispatchFn>(context, kContext, "Dispatch");
			const auto copy = Foreign<CopyFn>(context, kContext, "CopyResource");
			if (!setCS || !setUAVs || !dispatch || !copy) {
				logger::error("[TEST] foreigncompute: a context method was not found in Tripwire's slot names");
				g_state.failed = true;
				return;
			}
			// All slots waiting: the oldest copy is overwritten, as a plugin with a fixed ring does.
			const auto slot = g_state.next;
			g_state.next = (slot + 1) % kStaging;
			setCS(context, g_state.shader, nullptr, 0);
			setUAVs(context, 0, 1, &g_state.view, nullptr);
			dispatch(context, 1, 1, 1);
			ID3D11UnorderedAccessView* none = nullptr;
			setUAVs(context, 0, 1, &none, nullptr);
			setCS(context, nullptr, nullptr, 0);
			copy(context, g_state.staging[slot], g_state.counter);
			g_state.pending[slot] = true;
			++g_state.dispatches;
		}
	}

	void Start(std::uint32_t a_updates)
	{
		g_state.left = a_updates;
		logger::info("[TEST] foreigncompute: dispatching and reading back for {} updates", a_updates);
	}

	void OnGameUpdate()
	{
		if (!g_state.left || g_state.failed)
			return;
		--g_state.left;
		if (!g_state.made) {
			g_state.made = true;
			g_state.failed = !Make();
			if (g_state.failed) {
				logger::error("[TEST] foreigncompute: the shader or the buffers could not be made on the engine's device");
				return;
			}
		}
		Poll();
		Dispatch();
	}

	bool Check(std::string& a_error)
	{
		logger::info("[TEST] foreigncompute: {} dispatches, {} results, counter {}, {} skips, {} repeats, {} updates without a result; read 1/2/3/more updates late: {}/{}/{}/{}",
			g_state.dispatches, g_state.results, g_state.lastValue, g_state.skips, g_state.repeats, g_state.updatesWithout, g_state.lags[0],
			g_state.lags[1], g_state.lags[2], g_state.lags[3]);
		if (!g_state.dispatches || !g_state.results) {
			a_error = "foreigncompute dispatched or read nothing";
			return false;
		}
		if (g_state.lastValue + 2 * kStaging < g_state.dispatches || g_state.skips || g_state.repeats) {
			logger::error("[TEST] foreigncompute: the read-back counter does not follow the dispatches");
			a_error = "foreign compute results fell behind or skipped";
			return false;
		}
		return true;
	}
}

#else

namespace Testing::ForeignCompute
{
	void Start(std::uint32_t) {}
	void OnGameUpdate() {}
	bool Check(std::string&) { return true; }
}

#endif
