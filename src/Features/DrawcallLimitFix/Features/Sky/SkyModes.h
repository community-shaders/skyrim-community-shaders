#pragma once

#include "SceneRenderer/EngineAccess/Family/EngineModes.h"

#include <cstdint>

namespace DCLF::Features::Sky
{
	/** @brief The raw techniques, as Sky.hlsl's defines name them. */
	namespace Technique
	{
		enum : std::uint32_t
		{
			kSunOcclude,
			kSunGlare,
			kMoonAndStarsMask,
			kStars,
			kClouds,
			kCloudsLerp,
			kCloudsFade,
			kTexture,  // the sun and the moons
			kSky
		};
	}

	/** @brief The engine's state modes for a draw, as indices into its state tables. */
	struct Modes
	{
		std::uint32_t depth = 0, stencil = 0, fill = 0, cull = 0, depthBias = 0, scissor = 0;
		std::uint32_t blend = 0, alphaToCoverage = 0, write = 0, blendExtra = 0;
		bool alphaTest = false;

		bool operator==(const Modes&) const = default;
	};

	/** @brief What every pass of a view has. The engine's face render keeps its cull mode for every pass. */
	constexpr Modes ViewModes(bool a_face, bool a_twoSided)
	{
		namespace Mode = ::SceneRenderer::Family::Mode;
		return { .stencil = a_face ? 2u : 0u, .cull = a_face ? 2u : a_twoSided ? Mode::kCullNone :
		                                                                         Mode::kCullBack };
	}

	/**
	 * @brief The state the engine draws a sky pass with. a_twoSided and a_alphaTest are its sub-group's. The engine sets them once for the
	 * sub-group, then its technique, and restores the technique's state (BSSkyShader::RestoreTechnique, SE 100637) after its last pass. So
	 * the mask's alpha test holds for every moon. a_firstTechnique says that no pass before it in its list has another technique: a restore
	 * ends the write mode the engine set before the clouds.
	 */
	constexpr Modes ModesOf(std::uint32_t a_technique, bool a_face, bool a_twoSided, bool a_alphaTest, bool a_firstTechnique = true)
	{
		namespace Mode = ::SceneRenderer::Family::Mode;
		auto modes = ViewModes(a_face, a_twoSided);
		modes.alphaTest = a_alphaTest;
		modes.depth = Mode::kDepthTest;
		modes.write = Mode::kWriteOpaque;
		switch (a_technique) {
		case Technique::kSunOcclude:
			modes.blend = Mode::kBlendAdditive;
			modes.write = Mode::kWriteNothing;
			break;
		case Technique::kSunGlare:
			modes.depth = Mode::kDepthOff;
			modes.blend = Mode::kBlendAdditive;
			modes.write = Mode::kWriteBlended;
			break;
		case Technique::kMoonAndStarsMask:
			modes.alphaTest = true;
			modes.depth = Mode::kDepthTestWrite;
			modes.depthBias = 3;
			modes.write = Mode::kWriteNothing;
			break;
		case Technique::kStars:
			modes.blend = Mode::kBlendAdditive;
			break;
		case Technique::kClouds:
		case Technique::kCloudsLerp:
		case Technique::kCloudsFade:
			modes.blend = Mode::kBlendAlpha;
			modes.depthBias = 2;
			if (a_firstTechnique)
				modes.write = Mode::kWriteBlended;
			break;
		case Technique::kTexture:
			modes.blend = Mode::kBlendAdditive;
			modes.depthBias = 2;
			break;
		case Technique::kSky:
			modes.blend = Mode::kBlendAlpha;
			break;
		default:
			break;
		}
		return modes;
	}
}
