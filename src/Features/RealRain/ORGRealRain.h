#pragma once

#include "RenderGraph/Port.h"

#include <array>
#include <memory>
#include <string_view>

/**
 * @brief Real Rain's shells and curtains on the render graph, in guest and native mode. The D3D11 mode keeps RealRain's own path
 * (Layers.cpp). The refractive drops are the precipitation family's draws (Drawcall Limit Fix's Features/Precipitation).
 *
 * One client, "cs.real-rain" at EngineDraws, right after the precipitation draws: the drop sky table, the curtains' trace, their
 * composite, the copy of the trace for the next frame, the shell fields and the shells. The passes and programs follow the
 * settings: the client is registered while the shells or the curtains are on, whatever the weather. The textures hold more than one
 * texel only while it rains, and the run gates stay shut without rain. So rain that starts or stops is a frame revision that builds
 * no graph and no pipeline. A part joins the frame once the revision that holds it is adopted; until then the rain is drawn without
 * it.
 *
 * Only the world's own view has them, as on D3D11: the cubemap, the reflections and the other view sets draw no rain.
 * Setup failures are fatal. Render thread throughout. Free of ORG/Vulkan includes.
 */
class ORGRealRain : public RenderGraph::Port<ORGRealRain>
{
public:
	static constexpr std::string_view kName = "Real Rain";

	/** @brief What the rain's own draws know about the rain drawn this frame. */
	struct Rain
	{
		std::array<float, 16> occlusion{};  ///< Camera-relative world to the precipitation occlusion map, the drops' own rows
		float occlusionSize = 0.0f;         ///< That map's size, texels
		float cubeSize = 0.0f;              ///< Rain volume size, game units
	};

	/** @brief At SetupResources: the sampler, latch, gate and declarations. Programs build on the programs lane. */
	void Setup();

	/** @brief At Prepass, once a frame: notes what the client's next revision needs. */
	void Prepass();

	/** @brief After the precipitation draws of a frame that drew rain with Real Rain's drops: draws what the adopted revision holds. */
	void Draw(const Rain& a_rain);

	/** @brief The programs build again. The adopted ones draw until the new ones are built. */
	void ClearShaderCache();
	~ORGRealRain();

private:
	friend class RenderGraph::Port<ORGRealRain>;
	ORGRealRain();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
