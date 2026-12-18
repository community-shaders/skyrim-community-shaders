#include "RenderGraph/Engine/Tripwire/GuestDevice.h"
#include "Snapshot/EngineReads.h"

#include "Globals.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Engine/Tripwire/ForeignDraws.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "Utils/Switches.h"

#include <atomic>
#include <filesystem>
#include <intrin.h>

namespace RenderGraph::Engine::Tripwire
{
	namespace
	{
		/** @brief The installed handles. Never released, since the engine uses them until the process ends. */
		struct Guest
		{
			std::atomic<ID3D11Device*> device{ nullptr };
			std::atomic<ID3D11DeviceContext*> context{ nullptr };
		};

		Guest& GetGuest()
		{
			static Guest guest;
			return guest;
		}

		[[noreturn]] void FailGuest(std::string_view a_why)
		{
			::RenderGraph::Fatal("guest mode (DXVK with the render graph)",
				fmt::format("the engine's device and context could not be wrapped: {}. Guest mode withholds the engine's draws through these handles, so it "
							"cannot run without them. Set CS_ORG=0 to play without the render graph.",
					a_why));
		}

		/** @brief Whether a_address is in a DLL directly in SKSE/Plugins. CS's Streamline and DXVK are in folders below it. */
		bool InSksePlugin(const void* a_address)
		{
			HMODULE module = nullptr;
			wchar_t path[MAX_PATH]{};
			if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					static_cast<LPCWSTR>(a_address), &module))
				return false;
			const auto length = ::GetModuleFileNameW(module, path, MAX_PATH);
			if (!length || length == MAX_PATH)
				return false;
			const auto folder = std::filesystem::path(path).parent_path();
			return _wcsicmp(folder.filename().c_str(), L"Plugins") == 0 && _wcsicmp(folder.parent_path().filename().c_str(), L"SKSE") == 0;
		}

		struct SwapChainGetDevice
		{
			static HRESULT STDMETHODCALLTYPE thunk(IDXGISwapChain* a_this, REFIID a_riid, void** a_out)
			{
				const void* const caller = _ReturnAddress();
				if (auto* const device = EngineDevice(); device && a_this == globals::d3d::swapChain && InSksePlugin(caller) && ForeignDraws::IsForeign(caller))
					return device->QueryInterface(a_riid, a_out);
				return func(a_this, a_riid, a_out);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void InstallGuestDevice()
	{
		auto& guest = GetGuest();
		if (!::RenderGraph::Mode::Guest() || guest.context.load(std::memory_order_acquire))
			return;
		// InitD3D made the renderer, its device and context and both globals. Guest mode wraps them all or does not run.
		auto* renderer = CS_ENGINE_READ(Renderer, Other, RE::BSGraphics::Renderer::GetSingleton());
		if (!renderer)
			FailGuest("the engine's renderer does not exist after InitD3D");
		auto& data = renderer->GetRuntimeData();
		auto* device = reinterpret_cast<ID3D11Device*>(data.forwarder);
		auto* context = reinterpret_cast<ID3D11DeviceContext*>(data.context);
		// Device creation (SE 75589 / AE 77396) writes both globals once, from the same objects as RendererData's fields.
		REL::Relocation<ID3D11Device**> deviceGlobal{ REL::RelocationID(524729, 411348) };
		REL::Relocation<ID3D11DeviceContext**> contextGlobal{ REL::RelocationID(524771, 411391) };
		if (!device || !context || *deviceGlobal != device || *contextGlobal != context)
			FailGuest(fmt::format("RendererData's device and context do not match the globals (device {} / {}, context {} / {}); another mod may have replaced one",
				fmt::ptr(device), fmt::ptr(*deviceGlobal), fmt::ptr(context), fmt::ptr(*contextGlobal)));

		// The engine's reference moves to the handle, and the extra reference here is never dropped.
		// So an engine Release at shutdown frees nothing still in use, and DXVK's objects outlive the handles.
		auto guestDevice = CreateDevice({ .name = "Engine::Device" }, device);
		auto guestContext = CreateDeviceContext({ .name = "Engine::ImmediateContext" }, context);
		PairDeviceAndContext(guestDevice.get(), guestContext.get());
		KeepEngineObject(guestDevice.get());
		KeepEngineObject(guestContext.get());

		*deviceGlobal = guestDevice.get();
		*contextGlobal = guestContext.get();
		data.forwarder = reinterpret_cast<REX::W32::ID3D11Device*>(guestDevice.get());
		data.context = reinterpret_cast<REX::W32::ID3D11DeviceContext*>(guestContext.get());

		guest.device.store(guestDevice.detach(), std::memory_order_release);
		guest.context.store(guestContext.detach(), std::memory_order_release);
		logger::info(
			"[ORG] tripwire guest: the engine's device and immediate context are wrapping handles (device global, context global, "
			"RendererData +0x38/+0x40); CS keeps DXVK's own ({} / {})",
			static_cast<const void*>(device), static_cast<const void*>(context));
	}

	void InstallGuestSwapChain(IDXGISwapChain* a_swapChain)
	{
		if (::RenderGraph::Mode::Guest() && a_swapChain && EngineDevice())
			stl::detour_vfunc<7, SwapChainGetDevice>(a_swapChain);
	}

	void InstallNativeDevice(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
	{
		auto& guest = GetGuest();
		if (!a_device || !a_context || guest.context.load(std::memory_order_acquire))
			return;
		// The reference taken here is never dropped, as with the guest's.
		KeepEngineObject(a_device);
		KeepEngineObject(a_context);
		guest.device.store(a_device, std::memory_order_release);
		guest.context.store(a_context, std::memory_order_release);
		logger::info("[ORG] tripwire: the engine's device and immediate context are native handles ({} / {})", static_cast<const void*>(a_device), static_cast<const void*>(a_context));
	}

	bool GuestContextInstalled()
	{
		return GetGuest().context.load(std::memory_order_acquire) != nullptr;
	}

	ID3D11Device* EngineDevice()
	{
		return GetGuest().device.load(std::memory_order_acquire);
	}

	ID3D11DeviceContext* EngineContext()
	{
		if (auto* context = GetGuest().context.load(std::memory_order_acquire))
			return context;
		return globals::d3d::context;
	}
}
