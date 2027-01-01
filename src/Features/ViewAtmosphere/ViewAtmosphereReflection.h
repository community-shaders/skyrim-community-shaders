#pragma once

#include "RenderGraph/Port.h"

#include <memory>
#include <string_view>

/**
 * @brief Atmosphere and Fog's reflection medium. A frame's first cubemap render runs the sky SH, then the 32^3 omnidirectional medium.
 * The outputs are published for the session. DCLF's reflection faces read the first three in place of the main medium, and a run without
 * the medium copies zero parameters, which mean no medium.
 * Render thread. Setup failures are fatal.
 */
class ViewAtmosphereReflection : public RenderGraph::Port<ViewAtmosphereReflection>
{
public:
	static constexpr std::string_view kName = "Atmosphere and Fog reflections";

	static constexpr std::string_view kLuminanceId = "ViewAtmosphere::ReflectionLuminance";
	static constexpr std::string_view kTransmittanceId = "ViewAtmosphere::ReflectionTransmittance";
	static constexpr std::string_view kParametersId = "ViewAtmosphere::ReflectionParameters";
	static constexpr std::string_view kSkySHId = "ViewAtmosphere::ReflectionSkySH";

	/** @brief After ViewAtmospherePasses'. Does nothing without Physical Sky. */
	void Setup();

	~ViewAtmosphereReflection();

private:
	friend class RenderGraph::Port<ViewAtmosphereReflection>;
	ViewAtmosphereReflection();

	struct Impl;
	std::shared_ptr<Impl> impl;
};
