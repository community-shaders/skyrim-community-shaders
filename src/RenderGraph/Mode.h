#pragma once

// The graphics mode: which runtime renders the game and whether the render graph runs. It is worked out once at boot
// (Resolve), from the switches GraphicsAPI::ApplyAtBoot leaves: CS_ORG_NATIVE, CS_ORG_NATIVE_BACKEND, CS_ORG_NATIVE_LOCKSTEP, CS_ORG and
// CS_NATIVE_D3D11.
// Every "which mode is this" question reads it. Native::Active() asks something else: whether native mode's device exists yet.

namespace RenderGraph::Mode
{
	enum class Kind
	{
		SystemD3D11,   // CS_NATIVE_D3D11=1: the system's D3D11 runtime, no DXVK, no graph
		Dxvk,          // DXVK without the graph: CS_ORG=0 or features, or VR
		Guest,         // DXVK with the graph (when no native switch is set; GraphicsAPI sets them for its default, native Vulkan)
		NativeVulkan,  // CS_ORG_NATIVE=1: BasicRHI's Vulkan device, no DXVK
		NativeD3D12,   // CS_ORG_NATIVE=1 with CS_ORG_NATIVE_BACKEND=d3d12
	};

	/**
	 * @brief Works the mode out from the switches and logs it. Once, at plugin load, right after GraphicsAPI::ApplyAtBoot. Fatal for
	 * a backend that is not vulkan or d3d12, d3d12 without CS_ORG_NATIVE=1, or d3d12 in a build without it.
	 */
	void Resolve();

	/** @brief The mode Resolve worked out. Fatal before Resolve. Any thread. */
	Kind Current();

	const char* Name(Kind a_kind);

	/** @brief CS_ORG=features: DXVK requests the device features the graph uses, and the graph does not start. */
	bool OrgFeaturesOnly();

	/** @brief The render graph draws the frame: guest or native. The engine's draws are withheld there. */
	inline bool Graph()
	{
		const auto kind = Current();
		return kind == Kind::Guest || kind == Kind::NativeVulkan || kind == Kind::NativeD3D12;
	}

	/** @brief Native mode, either backend: no DXVK. */
	inline bool Native()
	{
		const auto kind = Current();
		return kind == Kind::NativeVulkan || kind == Kind::NativeD3D12;
	}

	/**
	 * @brief Native mode in lockstep (CS_ORG_NATIVE_LOCKSTEP=1, the menu's "Multithreaded engine" off): every routed update renders on
	 * the game thread right after its game frame, and the game thread waits for it before the next update. No render thread, no
	 * simulation lane, no presentation interpolation. False outside native mode. Any thread, after Resolve.
	 */
	bool Lockstep();

	inline bool Guest() { return Current() == Kind::Guest; }

	inline bool NativeD3D12() { return Current() == Kind::NativeD3D12; }
}
