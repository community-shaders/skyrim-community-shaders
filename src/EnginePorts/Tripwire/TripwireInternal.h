// Shared by the tripwire's own files.

#pragma once

#include "EnginePorts/Tripwire/PluginGaps.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "Utils/CodeAddress.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <iterator>

namespace RenderGraph::Engine::Tripwire
{
	namespace
	{
		/** @brief Later versions of the device, context and swap chain interfaces. Every CS caller handles a refusal, so it is not logged. */
		inline bool IsNativeUpgradeIid(REFIID a_riid)
		{
			static const IID kIids[] = { __uuidof(ID3D11Device1), __uuidof(ID3D11Device2), __uuidof(ID3D11Device3), __uuidof(ID3D11Device4),
				__uuidof(ID3D11Device5), __uuidof(ID3D11DeviceContext1), __uuidof(ID3D11DeviceContext2), __uuidof(ID3D11DeviceContext3),
				__uuidof(ID3D11DeviceContext4), __uuidof(IDXGISwapChain1), __uuidof(IDXGISwapChain2), __uuidof(IDXGISwapChain3), __uuidof(IDXGISwapChain4) };
			return std::find(std::begin(kIids), std::end(kIids), a_riid) != std::end(kIids);
		}

		/** @brief Notes a later interface a plugin asked for. It must cope with the refusal, as on an older system. */
		inline void NoteUpgradeRefused(const HandleCore& a_core, REFIID a_riid, const void* a_caller)
		{
			// CS's own code probes these often.
			if (Util::CodeAddress::IsOwnCode(a_caller))
				return;
			PluginGaps::Note(Detail::ThroughPatches(a_caller), InterfaceName(a_core.kind), "QueryInterface", "a later interface, answered with E_NOINTERFACE",
				fmt::format("{:08X}", a_riid.Data1));
		}
	}
}

// The start of a handle's method: who called it.
#define TW_SITE(Name)                                                                   \
	void* const twCaller = const_cast<void*>(Detail::ThroughPatches(_ReturnAddress())); \
	[[maybe_unused]] const Detail::CallSite twSite { static_cast<std::uint16_t>(Slot::Name), #Name, twCaller }
