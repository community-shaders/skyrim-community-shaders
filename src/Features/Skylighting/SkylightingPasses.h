#pragma once

#include "RenderGraph/Port.h"

#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <string_view>

struct Skylighting;

namespace GraphResources
{
	class Texture2D;
}

/**
* @brief Skylighting's per-frame probe update as a compute pass at the Prepass anchor.
*
* The five probe volumes are one texel each in an interior cell (VolumesExist). A reset is a flag (Skylighting::probesStale), with which
* the update writes all of them anew.
* DCLF's shadow epoch clears and draws the sky occlusion map. Every ZENITH_INTERVAL-th map is the top-down zenith capture, which the update's run
* first copies into the zenith map. Render thread throughout.
*/
class SkylightingPasses : public RenderGraph::Port<SkylightingPasses>
{
public:
	static constexpr std::string_view kName = "Skylighting";

	// The published ids.
	static constexpr std::string_view kProbeArrayId = "Skylighting::ProbeArray";
	static constexpr std::string_view kShadowVisibilityId = "Skylighting::ShadowVisibility";
	static constexpr std::string_view kCoverageId = "Skylighting::ProbeCoverage";
	static constexpr std::string_view kZenithId = "Skylighting::ZenithOcclusion";
	static constexpr std::string_view kOcclusionId = "Skylighting::Occlusion";

	/**
	* @brief a_map is the description the occlusion map and the zenith capture take, and a_dsvFormat the format the map's draws were
	* built for.
	*/
	void Setup(const Skylighting& a_feature, const D3D11_TEXTURE2D_DESC& a_map, DXGI_FORMAT a_dsvFormat);

	/** @brief Null before Setup. DCLF's shadow epoch names the target by its D3D11 texture and depth view. */
	const GraphResources::Texture2D* OcclusionMap() const;

	/** @brief Whether the adopted revision has the probe volumes at their size. */
	bool VolumesExist() const;

	/** @brief Whether the adopted revision has the client, with its zenith copy and probe update. */
	bool HasClient() const;

	/** @brief At Prepass on a frame that drew the sky map. The run copies a zenith frame's map before the update. */
	void Update(const Skylighting& a_feature);

	~SkylightingPasses();

private:
	friend class RenderGraph::Port<SkylightingPasses>;
	SkylightingPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
