#pragma once

#include "RenderGraph/Port.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

/**
* @brief Exponential Height Fog's volumetric fog, at the Prepass anchor: the compute passes of the near and the far volume, then the
* copies into their histories. DCLF's draws read the integrated volumes at t19 and t22. The volumes and the client follow their
* settings through the frame revisions. A failure is fatal. Render thread throughout.
*/
class ExponentialHeightFogPasses : public RenderGraph::Port<ExponentialHeightFogPasses>
{
public:
	static constexpr std::string_view kName = "Exponential Height Fog";

	/** @brief The integrated volumes' published ids. */
	static constexpr std::string_view kNearIntegratedId = "ExponentialHeightFog::IntegratedLightScattering";
	static constexpr std::string_view kFarIntegratedId = "ExponentialHeightFog::FarIntegratedLightScattering";

	/** @brief Once, at SetupResources. */
	void Setup();

	/** @brief Whether the volumes are on and a submitted run wrote their current versions. A new version holds no fog yet. */
	bool Readable() const;

	/** @brief The volumes' slice counts, near then far. Null until they are Readable. */
	std::optional<std::pair<std::uint32_t, std::uint32_t>> Slices() const;

	/** @brief Whether the adopted revision has the volumes on. */
	bool VolumesOn() const;
	~ExponentialHeightFogPasses();

private:
	friend class RenderGraph::Port<ExponentialHeightFogPasses>;
	ExponentialHeightFogPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
