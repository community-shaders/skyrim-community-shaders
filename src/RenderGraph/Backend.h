#pragma once

#include <rhi.h>

#include <string>

/** @brief The BasicRHI backend the device was made on, and what its draws need. Before the device exists, ask Mode.h. */
namespace RenderGraph::Backend
{
	const char* Name(rhi::Backend a_backend);

	void SetActive(rhi::Backend a_backend);

	/** @brief Vulkan until SetActive says otherwise. Any thread. */
	rhi::Backend Active();

	inline bool IsD3D12() { return Active() == rhi::Backend::D3D12; }

	/** @brief Whether the D3D12 device's vertex stages read SV_StartInstanceLocation. Called once, before SetActive. */
	void SetD3D12StartInstance(bool a_supported);

	/**
	 * @brief Whether draws need their first instance in a root constant: D3D12's SV_InstanceID does not count it, and only Shader Model 6.8
	 * has SV_StartInstanceLocation (DCLF_START_INSTANCE). Always false on Vulkan.
	 */
	bool D3D12InstanceWord();

	/** @brief Called once, before SetActive. */
	void SetBoundDrawRows(bool a_bound);

	/**
	 * @brief Whether a plain draw binds its pipeline and material rows as constant buffers from its indirect arguments, so Lighting's pixel
	 * stage reads them without a heap index. Needs IndirectCommandsFeatureInfo::fastConstantBufferArguments and no D3D12InstanceWord. Else
	 * the stage reads the rows as raw buffers.
	 */
	bool BoundDrawRows();

	/** @brief The CS_ORG_D3D12 CMake option. */
	bool D3D12Built();
}
