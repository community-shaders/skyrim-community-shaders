#pragma once

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
 * @brief Two clients that follow the frame revisions. The medium's owns the atlases and the parameters that Common/ViewAtmosphere.hlsli and
 * DCLF read. While the shared volume is off, the atlas is one texel, the parameters say "no medium", and Exponential Height Fog's own
 * volumes are the fog. The composite's draws the medium, the clouds and lightning into kMAIN after the water, while the fog is on or
 * Physical Sky renders.
 * Render thread. Setup failures are fatal.
 */
class ViewAtmospherePasses : public RenderGraph::Port<ViewAtmospherePasses>
{
public:
	static constexpr std::string_view kName = "Atmosphere and Fog";

	static constexpr std::string_view kLuminanceId = "ViewAtmosphere::Luminance";
	static constexpr std::string_view kTransmittanceId = "ViewAtmosphere::Transmittance";
	static constexpr std::string_view kParametersId = "ViewAtmosphere::Parameters";

	void Setup();

	/** @brief At every Prepass. What it finds for the composite is used when the next revision starts. */
	void Prepass();

	/** @brief Whether this frame's medium is composed after the water (SharedData::PostWaterComposite). Stable within a frame. */
	bool CompositeActive() const;

	/** @brief Runs the composite once a main-view frame. */
	void CompositeAfterWater();

	/** @brief Whether the shared volume replaces Exponential Height Fog's volumes and Physical Sky's AP shadow. Stable within a frame. */
	bool SharedVolumeActive() const;

	/** @brief What SharedVolumeAt reads. Empty before Setup. */
	RenderGraph::Frame::Dependencies SharedVolumeDependencies() const;

	/** @brief Whether the shared volume runs for a revision's values. False before Setup. */
	bool SharedVolumeAt(const RenderGraph::Frame::Inputs& a_in) const;

	~ViewAtmospherePasses();

private:
	friend class RenderGraph::Port<ViewAtmospherePasses>;
	ViewAtmospherePasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
