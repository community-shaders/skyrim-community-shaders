#pragma once

// BSLightingShader::SetupGeometry's PerGeometry values per pipeline and frame. Per-object values are in LightingConstants.

#include <array>
#include <cstdint>

#include "SceneRenderer/Shading/ConstantEvaluator.h"

namespace RE
{
	class BSLight;
}

namespace SceneRenderer::GeometryPort
{

	/**
	 * @brief What a PerGeometry block takes per frame, as SetupGeometry (AE 107300) would compute it now. Sampled in the game half.
	 * Assumes Community Shaders' world-space patch at AE SetupGeometry+0x71, so the model-space branches never run.
	 */
	struct PipelineFrame
	{
		// ShadowSceneNode[0]->sunLight. Without it nothing below holds.
		bool sun = false;
		// PS DirLightDirection (3): D3DXVec3Normalize(-NiDirectionalLight+0x140), through the engine's own import (AE 417053).
		float dirLightDirection[3]{};
		// PS DirLightColor (4): NiLight diffuse (+0x11c) x (NiLight fade +0x134 x ImageSpaceManager (*AE 414660) +0xe0).
		float dirLightColor[3]{};
		// PS DirectionalAmbient (5): BSShaderManager::State+0xc8 (AE 390984), a 3x3 then a column. Stored as the 3x3's rows with the column in w.
		float directionalAmbient[12]{};
		// VS EyePosition (2), xyz: the accumulator's eye less posAdjust. Zero in a scene drawn with its own camera, which sets both.
		float eyePosition[3]{};
		// PS SSRParams (16), xyz: the settings at AE 391427 and AE 391430, and the auxiliary-target switch AE 415095.
		// The switch is 1 only inside the post-resolve-depth passes AE 106584 and AE 106588.
		float ssrParams[3]{};
		// PS WorldMapOverlayParametersPS (17) for WorldMap passes: AE 414642. The vertex stage takes the drawn eye, not WorldMapOverlayParameters.
		float worldMapPS[4]{};
	};

	/** @brief The units of light colours. */
	enum class Units : std::uint8_t
	{
		Scene,   // what the world is lit in: Linear Lighting's working space while it is on, Sky Sync's physical sun
		Engine,  // the engine's own, for a target that shows the shader's output with no exposure or tonemapping after it
	};

	/** @brief The world's sun (ShadowSceneNode 0). */
	PipelineFrame SamplePipelineFrame();
	/** @brief Another scene's sun, such as a menu's. a_hdr, when given, scales DirLightColor in place of the ImageSpace manager's multiplier. */
	PipelineFrame SamplePipelineFrame(const RE::BSLight* a_sun, const float* a_hdr = nullptr, Units a_units = Units::Scene);

	/** @brief What SetupGeometry writes for a pipeline's template pass with the sun alone. kUnwrittenBits mark the rest, per-object ones included. False without a sun. */
	bool PipelineGeometryConstants(std::uint32_t a_passDescriptor, const PipelineFrame& a_frame, GeometryConstants& a_out);

	/** @brief a_frame has a sun. */
	void WriteFrameLighting(const PipelineFrame& a_frame, std::array<float, 24>& a_out);
}
