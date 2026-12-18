#include "RenderGraph/Mode.h"

#include "RenderGraph/Backend.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"

#include <atomic>

namespace RenderGraph::Mode
{
	namespace
	{
		constexpr int kUnresolved = -1;
		std::atomic<int> g_kind{ kUnresolved };
		std::atomic<bool> g_lockstep{ false };

		Kind FromSwitches()
		{
			const auto backend = Switches::Value("CS_ORG_NATIVE_BACKEND");
			const bool d3d12 = Switches::EqualsNoCase("CS_ORG_NATIVE_BACKEND", "d3d12");
			if (!backend.empty() && !d3d12 && !Switches::EqualsNoCase("CS_ORG_NATIVE_BACKEND", "vulkan"))
				Fatal("graphics mode", fmt::format("CS_ORG_NATIVE_BACKEND={} is not a backend (vulkan or d3d12)", backend));
			if (Switches::On("CS_ORG_NATIVE")) {
				if (d3d12 && !Backend::D3D12Built())
					Fatal("graphics mode", "CS_ORG_NATIVE_BACKEND=d3d12, but this build has no D3D12 backend (built with CS_ORG_D3D12=OFF)");
				// VR's engine loop was not checked, so it never runs on the graph.
				if (REL::Module::IsVR())
					Fatal("graphics mode", "native mode (CS_ORG_NATIVE=1) does not run in Skyrim VR");
				return d3d12 ? Kind::NativeD3D12 : Kind::NativeVulkan;
			}
			if (d3d12)
				Fatal("graphics mode",
					"CS_ORG_NATIVE_BACKEND=d3d12 needs CS_ORG_NATIVE=1: DXVK runs the game on Vulkan, so the render graph cannot share a D3D12 device with it");
			if (Switches::On("CS_NATIVE_D3D11"))
				return Kind::SystemD3D11;
			if (REL::Module::IsVR() || Switches::Off("CS_ORG") || OrgFeaturesOnly())
				return Kind::Dxvk;
			return Kind::Guest;
		}
	}

	void Resolve()
	{
		const auto kind = FromSwitches();
		int unresolved = kUnresolved;
		const bool native = kind == Kind::NativeVulkan || kind == Kind::NativeD3D12;
		const bool lockstep = native && Switches::On("CS_ORG_NATIVE_LOCKSTEP");
		if (!native && Switches::On("CS_ORG_NATIVE_LOCKSTEP"))
			logger::info("[ORG] CS_ORG_NATIVE_LOCKSTEP=1 has no effect outside native mode: {} runs on one thread already", Name(kind));
		g_lockstep.store(lockstep, std::memory_order_relaxed);
		if (!g_kind.compare_exchange_strong(unresolved, static_cast<int>(kind), std::memory_order_acq_rel))
			Fatal("graphics mode", "resolved twice");
		logger::info("[ORG] graphics mode: {}{}", Name(kind), lockstep ? ", lockstep (input, update and render in order on the main thread)" : "");
	}

	Kind Current()
	{
		const int kind = g_kind.load(std::memory_order_acquire);
		if (kind == kUnresolved)
			Fatal("graphics mode", "read before the boot resolved it (Mode::Resolve after GraphicsAPI::ApplyAtBoot)");
		return static_cast<Kind>(kind);
	}

	bool Lockstep()
	{
		(void)Current();
		return g_lockstep.load(std::memory_order_relaxed);
	}

	const char* Name(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::SystemD3D11:
			return "system D3D11 (CS_NATIVE_D3D11=1)";
		case Kind::Dxvk:
			return "DXVK without the render graph";
		case Kind::Guest:
			return "guest (DXVK with the render graph)";
		case Kind::NativeVulkan:
			return "native Vulkan";
		case Kind::NativeD3D12:
			return "native D3D12";
		}
		return "unknown";
	}

	bool OrgFeaturesOnly()
	{
		return Switches::Equals("CS_ORG", "features");
	}
}
