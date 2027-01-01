#include "RenderGraph/Mode.h"

#include "I18n/I18n.h"
#include "RenderGraph/Fatal.h"

#include <atomic>

namespace RenderGraph::Mode
{
	namespace
	{
		constexpr int kUnresolved = -1;
		std::atomic<int> g_kind{ kUnresolved };
		std::atomic<bool> g_lockstep{ false };
	}

	void Resolve(Kind a_kind, bool a_lockstep)
	{
		g_lockstep.store(a_lockstep, std::memory_order_relaxed);
		int unresolved = kUnresolved;
		if (!g_kind.compare_exchange_strong(unresolved, static_cast<int>(a_kind), std::memory_order_acq_rel))
			Fatal("graphics mode", "resolved twice");
	}

	Kind Current()
	{
		const int kind = g_kind.load(std::memory_order_acquire);
		if (kind == kUnresolved)
			Fatal("graphics mode", "read before the boot resolved it (GraphicsAPI::ApplyAtBoot)");
		return static_cast<Kind>(kind);
	}

	bool Lockstep()
	{
		(void)Current();
		return g_lockstep.load(std::memory_order_relaxed);
	}

	const char* Name(Kind a_kind)
	{
		return a_kind == Kind::NativeD3D12 ? "native D3D12" : "native Vulkan";
	}

	const char* Label(Kind a_kind)
	{
		return a_kind == Kind::NativeD3D12 ? T("feature.graphics_api.mode_d3d12", "DirectX 12") : T("feature.graphics_api.mode_vulkan", "Vulkan");
	}
}
