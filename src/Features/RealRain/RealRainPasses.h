#pragma once

#include "RenderGraph/Port.h"

#include <array>
#include <memory>
#include <string_view>

/**
 * @brief Real Rain's shells and curtains on the render graph. The refractive drops are the precipitation family's draws (Drawcall Limit Fix's Features/Precipitation).
 *
 * They run right after the precipitation draws, for the world's own view only. The passes and programs follow the settings, not the
 * weather. A part is drawn once the frame revision that holds it is adopted. Render thread.
 */
class RealRainPasses : public RenderGraph::Port<RealRainPasses>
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

	void Setup();

	/** @brief At Prepass, once a frame: notes what the client's next revision needs. */
	void Prepass();

	/** @brief After the precipitation draws of a frame that drew rain with Real Rain's drops: draws what the adopted revision holds. */
	void Draw(const Rain& a_rain);

	~RealRainPasses();

private:
	friend class RenderGraph::Port<RealRainPasses>;
	RealRainPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
