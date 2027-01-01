#include "SceneRenderer/Shading/GeometryPort.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

#include "Features/LinearLighting.h"
#include "Globals.h"

namespace SceneRenderer::GeometryPort
{
	namespace
	{
		using Engine::At;
		using Engine::Global;

		static_assert(std::is_same_v<FrameLighting, std::array<float, 24>>);

		// Read by SetupGeometry (AE 107300).
		constexpr Engine::Offset kVec3NormalizeImport{ { 417053 }, { 228300 } };  // D3DXVec3Normalize's IAT slot (the thunk at AE 109818)
		constexpr std::size_t kImageSpaceHdr = 0xe0;
		constexpr std::size_t kBSLightNiLight = 0x48;  // BSLight -> NiLight*
		constexpr std::size_t kNiLightFade = 0x134;
		constexpr std::size_t kNiLightDirection = 0x140;                         // NiDirectionalLight's world direction
		constexpr Engine::Offset kDirectionalAmbient{ { 390984 }, { 513243 } };  // BSShaderManager::State+0xc8
		constexpr Engine::Offset kSsrX{ { 391427 }, { 513554 } };                // Setting values (ConfigureR)
		constexpr Engine::Offset kSsrY{ { 391430 }, { 513556 } };
		constexpr Engine::Offset kSsrAuxiliary{ { 415095 }, { 528149 } };
		constexpr Engine::Offset kWorldMapPS{ { 414642 }, { 527680 } };

		constexpr std::uint32_t kPSDirLightColor = PSVariable("DirLightColor");
		constexpr std::uint32_t kPSDirectionalAmbient = PSVariable("DirectionalAmbient");
		constexpr std::uint32_t kPSWorldMapOverlay = PSVariable("WorldMapOverlayParametersPS");

		// ShaderCache.h LightingShaderFlags.
		constexpr std::uint32_t kSpecular = 1u << 9;
		constexpr std::uint32_t kWorldMap = 1u << 18;
		constexpr std::uint32_t kEyeFlags = 0x21c00u;  // SoftLighting, RimLighting, BackLighting, AmbientSpecular

		/** @brief What SetupGeometry reads at BSLightingShader+0x94 for the template pass, with bits 3-5, the lights past the sun, 0. */
		std::uint32_t RawTechniqueOf(std::uint32_t a_passDescriptor)
		{
			return Extensions::LightingRawTechnique(SetupTechniqueDescriptor(a_passDescriptor)) & ~0x38u;
		}

		/** @brief SetupGeometry's bVar13: Envmap, MultilayerParallax, Eye, Specular, 0x21c00. */
		bool WritesEye(std::uint32_t a_raw)
		{
			const std::uint32_t technique = (a_raw >> 24) & 0x3f;
			return technique == 1 || technique == 0xb || technique == 0x10 || (a_raw & kSpecular) || (a_raw & kEyeFlags);
		}

		float* VariableAt(ConstantBlock& a_block, const StageLayout& a_layout, std::uint32_t a_variable)
		{
			return &a_block.floats[a_layout.offset[a_variable]];
		}

		/** @brief The lighting and eye, which move every frame. */
		void WriteFrameValues(std::uint32_t a_raw, const PipelineFrame& a_frame, GeometryConstants& a_out)
		{
			const auto& vsLayout = LightingVSLayout();
			const auto& psLayout = LightingPSLayout();
			// xyz only. The engine leaves w.
			std::memcpy(VariableAt(a_out.ps, psLayout, kPSDirLightColor), a_frame.dirLightColor, sizeof(a_frame.dirLightColor));
			std::memcpy(VariableAt(a_out.ps, psLayout, kPSDirLightDirection), a_frame.dirLightDirection, sizeof(a_frame.dirLightDirection));
			std::memcpy(VariableAt(a_out.ps, psLayout, kPSDirectionalAmbient), a_frame.directionalAmbient, sizeof(a_frame.directionalAmbient));
			if (WritesEye(a_raw))
				std::memcpy(VariableAt(a_out.vs, vsLayout, kVSEyePosition), a_frame.eyePosition, sizeof(a_frame.eyePosition));
		}
	}

	PipelineFrame SamplePipelineFrame()
	{
		// SetupGeometry reads it through BSLight+0x48.
		const auto* shaderState = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
		auto* sceneNode = shaderState ? shaderState->shadowSceneNode[0] : nullptr;
		return SamplePipelineFrame(sceneNode ? sceneNode->GetRuntimeData().sunLight : nullptr);
	}

	PipelineFrame SamplePipelineFrame(const RE::BSLight* a_sun, const float* a_hdr, Units a_units)
	{
		CS_ENGINE_READ_MARK(ShaderManagerState);
		PipelineFrame frame;
		const RE::BSLight* sun = a_sun;
		const auto* light = sun ? At<const std::byte* const>(sun, kBSLightNiLight) : nullptr;
		const auto* imageSpace = Global<const std::byte* const>(Engine::Address::kImageSpaceManager);
		if (light && imageSpace) {
			frame.sun = true;
			// AE 107300 + 0x595: the fade times the HDR multiplier, then each channel.
			const float fade = At<const float>(light, kNiLightFade);
			const float scale = fade * (a_hdr ? *a_hdr : At<const float>(imageSpace, kImageSpaceHdr));
			const auto& linearLighting = globals::features::linearLighting;
			const auto* niLight = reinterpret_cast<const RE::NiLight*>(light);
			// Linear Lighting's LightingGeometryUpload rewrites it while it is on or overrides the sun: the colour in the working space, and an overridden
			// sun's without the HDR multiplier.
			const bool overridden = linearLighting.IsSunlightOverridden(niLight);
			const bool working = a_units == Units::Scene && linearLighting.loaded && (linearLighting.IsLinearLightingActive() || overridden);
			const auto colour = working ? linearLighting.LightColorToWorking(niLight) * (overridden ? fade : scale) :
			                              (a_units == Units::Engine ? linearLighting.EngineLightColor(niLight) : niLight->GetLightRuntimeData().diffuse) * scale;
			frame.dirLightColor[0] = colour.red;
			frame.dirLightColor[1] = colour.green;
			frame.dirLightColor[2] = colour.blue;
			// AE 107300 + 0x5e2: negated with a sign flip (xorps AE 187065; SE's multiply by -1.0 gives the same bits), then normalized through the
			// engine's own D3DXVec3Normalize import, so the bits match.
			const float negated[3] = { -At<const float>(light, kNiLightDirection), -At<const float>(light, kNiLightDirection + 4),
				-At<const float>(light, kNiLightDirection + 8) };
			using Vec3Normalize = float* (*)(float*, const float*);
			const auto normalize = Global<const Vec3Normalize>(kVec3NormalizeImport);
			normalize(frame.dirLightDirection, negated);
		}

		// AE 107300 + 0x917: row r is the 3x3's row r with the column's entry r (floats 9-11) as w.
		std::optional<::LinearLighting::EngineAmbient> engineAmbient;
		if (a_units == Units::Engine)
			engineAmbient = globals::features::linearLighting.GetEngineAmbient();
		const float* ambient = engineAmbient ? &engineAmbient->directional.rotate.entry[0][0] : &Global<const float>(kDirectionalAmbient);
		for (std::uint32_t r = 0; r < 3; ++r) {
			frame.directionalAmbient[r * 4 + 0] = ambient[r * 3 + 0];
			frame.directionalAmbient[r * 4 + 1] = ambient[r * 3 + 1];
			frame.directionalAmbient[r * 4 + 2] = ambient[r * 3 + 2];
			frame.directionalAmbient[r * 4 + 3] = ambient[9 + r];
		}

		// AE 107300 + 0x1243: x, then y + x, then the auxiliary-target switch. addss gives the same bits either way round.
		frame.ssrParams[0] = Global<const float>(kSsrX);
		frame.ssrParams[1] = Global<const float>(kSsrY) + Global<const float>(kSsrX);
		frame.ssrParams[2] = Global<const float>(kSsrAuxiliary);

		// AE 77477: a float4 copy.
		std::memcpy(frame.worldMapPS, &Global<const float>(kWorldMapPS), sizeof(frame.worldMapPS));
		return frame;
	}

	bool PipelineGeometryConstants(std::uint32_t a_passDescriptor, const PipelineFrame& a_frame, GeometryConstants& a_out)
	{
		a_out.vs.Reset();
		a_out.ps.Reset();
		if (!a_frame.sun)
			return false;
		const auto& psLayout = LightingPSLayout();
		const std::uint32_t raw = RawTechniqueOf(a_passDescriptor);

		WriteFrameValues(raw, a_frame, a_out);

		// AE 107300 + 0xa3c: the raw technique's light counts in bits 3-5 and 6-8. The point light routine (AE 107313) only runs for a light count
		// above 0, so ShadowLightMaskSelect stays unwritten.
		float* counts = VariableAt(a_out.ps, psLayout, kPSNumLights);
		counts[0] = static_cast<float>(static_cast<std::int32_t>((raw >> 3) & 7));
		counts[1] = static_cast<float>(static_cast<std::int32_t>((raw >> 6) & 7));
		for (const std::uint32_t v : { kPSPointLightPosition, kPSPointLightColor })
			std::fill_n(VariableAt(a_out.ps, psLayout, v), psLayout.size[v], 0.0f);

		// AE 107300 + 0x1071.
		if (raw & kWorldMap)
			std::memcpy(VariableAt(a_out.ps, psLayout, kPSWorldMapOverlay), a_frame.worldMapPS, sizeof(a_frame.worldMapPS));

		// For every pass. w is the object's specular LOD fade.
		float* ssr = VariableAt(a_out.ps, psLayout, kPSSSRParams);
		std::memcpy(ssr, a_frame.ssrParams, sizeof(a_frame.ssrParams));
		return true;
	}

	void WriteFrameLighting(const PipelineFrame& a_frame, std::array<float, 24>& a_out)
	{
		// FrameLighting's rows: DirLightDirection (0), DirLightColor (1), DirectionalAmbient (2-4). No stage reads row 5.
		std::ranges::copy(a_frame.dirLightDirection, a_out.begin());
		std::ranges::copy(a_frame.dirLightColor, a_out.begin() + 4);
		std::ranges::copy(a_frame.directionalAmbient, a_out.begin() + 8);
	}

}
