#pragma once

#include "RenderGraph/Port.h"

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <span>
#include <string_view>

/**
* @brief Light Limit Fix's clustered light culling, at the Prepass anchor: the light lists that Lighting, Effect and Water draws
* read. The cluster buffers follow the render size, a new version for each. A failure is fatal.
*/
class LightCulling : public RenderGraph::Port<LightCulling>
{
public:
	static constexpr std::string_view kName = "Light culling";

	/** @brief The published ids at t35, t36 and t37. */
	static constexpr std::string_view kLightsId = "LightLimitFix::Lights";
	static constexpr std::string_view kLightIndexListId = "LightLimitFix::LightIndexList";
	static constexpr std::string_view kLightGridId = "LightLimitFix::LightGrid";

	struct FrameInputs
	{
		std::span<const std::byte> lights;
		uint32_t lightCount = 0;
		float lightsNear = 0.0f;
		float lightsFar = 0.0f;
	};

	/** @brief a_clusterCapacity is the grid used while the render size is still zero. */
	void Setup(const std::array<uint32_t, 3>& a_clusterCapacity, uint32_t a_maxLights, uint32_t a_lightStride, uint32_t a_maxLightsPerCluster);

	/** @brief Render thread, before the Prepass anchor runs: copies the frame's lights for its commit. */
	void SetFrame(const FrameInputs& a_inputs);

	/** @brief Render thread. The cluster grid the frame's buffers hold, 64 pixels of the render size a cluster. Zeros when inactive. */
	std::array<uint32_t, 3> ClusterGrid() const;

	~LightCulling();

private:
	friend class RenderGraph::Port<LightCulling>;
	LightCulling();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
