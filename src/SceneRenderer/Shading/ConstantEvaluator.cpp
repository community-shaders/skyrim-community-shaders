#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/EngineAccess/Capture/MapScene.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/EngineReads.h"

#include "RenderGraph/Frame/Variables.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/MaterialPort.h"

#include "State.h"

namespace SceneRenderer
{
	namespace
	{
		// Larger than 4 floats, or read by nothing. World, PreviousWorld, TextureProj and DirectionalAmbient are float3x4. Bones needs no real
		// storage, and Light Limit Fix leaves the point light arrays unused.
		constexpr std::pair<std::uint32_t, std::uint32_t> kLightingVSSized[] = { { 0, 12 }, { 1, 12 }, { 6, 12 } };
		constexpr std::uint32_t kLightingVSScratch[] = { 16 };
		constexpr std::pair<std::uint32_t, std::uint32_t> kLightingPSSized[] = { { 5, 12 }, { 1, 28 }, { 2, 28 } };
		constexpr std::uint32_t kLightingPSScratch[] = { 1, 2 };
	}

	const StageLayout& LightingVSLayout()
	{
		static const StageLayout layout = MakeStageLayout(kLightingVSVariables, kLightingVSSized, kLightingVSScratch);
		return layout;
	}

	const StageLayout& LightingPSLayout()
	{
		static const StageLayout layout = MakeStageLayout(kLightingPSVariables, kLightingPSSized, kLightingPSScratch);
		return layout;
	}

	const Api::MaterialPortContribution& Extensions::CoreLightingPort()
	{
		// Kind 0, BSLightingShader's space.
		static const Api::MaterialPortContribution lighting{
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Lighting),
			.vs = { .variables = kLightingVSVariables, .sized = kLightingVSSized, .scratch = kLightingVSScratch, .groups = { kVSGroups[0], kVSGroups[1], kVSGroups[2] }, .first = { kVSFirstVariable[0], kVSFirstVariable[1], kVSFirstVariable[2] } },
			.ps = { .variables = kLightingPSVariables, .sized = kLightingPSSized, .scratch = kLightingPSScratch, .groups = { kPSGroups[0], kPSGroups[1], kPSGroups[2] }, .first = { kPSFirstVariable[0], kPSFirstVariable[1], kPSFirstVariable[2] } },
			.rules = { .passEnumBase = 0x4800002Du, .deferredPixelBit = kLightingPixelDeferred, .projectedPassBit = kPassProjectedUV, .frameVSVariable = 11 },
		};
		return lighting;
	}

	void ConstantBlock::Reset()
	{
		floats.fill(std::bit_cast<float>(kUnwrittenBits));
	}

	TechniqueInputs SampleTechniqueInputs()
	{
		TechniqueInputs in;
		// The loaded grid's centre and half extents (AE 390958, written by AE 105650), less 15 units in z and w (AE 470029). The engine also
		// subtracts posAdjust from the centre; DCLF's vertex shader subtracts its own eye, so this changes only with the grid.
		static const REL::Relocation<const float*> margin{ REL::Offset(Engine::Address::kHighDetailMargin) };
		const auto range = MapScene::HighDetailRange();
		in.highDetailRange = { range[0], range[1], range[2] - *margin.get(), range[3] - *margin.get() };
		// The shadow mask in t14. Its filter is point unless iShadowMaskQuarter is 4.
		if (auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer)) {
			const auto& target = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kSHADOW_MASK];
			in.shadowMask = reinterpret_cast<ID3D11ShaderResourceView*>(target.SRV);
			if (target.texture) {
				// The graph's mask is at the render size, which the engine's object does not follow.
				const auto shape = ::RenderGraph::Frame::Vars::Written(::RenderGraph::Frame::Vars::EngineTargetShapes()).colours[RE::RENDER_TARGETS::kSHADOW_MASK];
				in.shadowMaskSized = shape.width && shape.height;
				if (in.shadowMaskSized)
					in.shadowMaskInverseSize = { 1.0f / static_cast<float>(shape.width), 1.0f / static_cast<float>(shape.height) };
			}
		}
		static RE::Setting* quarter = CS_ENGINE_READ(Ini, RE::GetINISetting("iShadowMaskQuarter:Display"));
		in.shadowMaskFilter = (quarter && quarter->GetInteger() != 4) ? 1u : 0u;
		const auto& shaderState = CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton());
		SampleFog(shaderState.shadowSceneNode[shaderState.sceneGraph], in);
		in.invFrameBufferRange = shaderState.invFrameBufferRange;
		static const REL::Relocation<const float*> filterX{ RELOCATION_ID(513745, 391710) }, filterY{ RELOCATION_ID(513747, 391713) };
		in.effectFiltering = { *filterX.get(), *filterY.get() };
		// Copied when the shader is created.
		static RE::Setting* clampSettings[3] = {
			CS_ENGINE_READ(Ini, RE::GetINISetting("fLightingOutputColourClampPostLit:General")),
			CS_ENGINE_READ(Ini, RE::GetINISetting("fLightingOutputColourClampPostEnv:General")),
			CS_ENGINE_READ(Ini, RE::GetINISetting("fLightingOutputColourClampPostSpec:General")),
		};
		for (std::uint32_t i = 0; i < 3; ++i)
			in.colourClamp[i] = clampSettings[i] ? clampSettings[i]->GetFloat() : 1.0f;
		return in;
	}

	void SampleFog(const RE::ShadowSceneNode* a_sceneNode, TechniqueInputs& a_inputs)
	{
		a_inputs.fog = false;
		if (const auto* fog = a_sceneNode ? a_sceneNode->GetRuntimeData().fogProperty.get() : nullptr) {
			a_inputs.fog = true;
			a_inputs.fogNear = fog->nearDistance;
			a_inputs.fogFar = fog->farDistance;
			a_inputs.fogPower = fog->power;
			a_inputs.fogClamp = fog->clamp;
			a_inputs.fogNearColor = { fog->nearColor.red, fog->nearColor.green, fog->nearColor.blue };
			a_inputs.fogFarColor = { fog->farColor.red, fog->farColor.green, fog->farColor.blue };
		}
	}

	std::array<std::uint32_t, kPixelTextureSlots> TechniqueFilterModes(std::uint32_t a_technique)
	{
		constexpr auto kAnisotropic = static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kAnisotropic);
		std::array<std::uint32_t, kPixelTextureSlots> modes;
		modes.fill(kUnwrittenFilterMode);
		modes[0] = modes[1] = kAnisotropic;
		modes[kTerrainVTSamplerSlot] = kAnisotropic;
		switch (a_technique) {
		case 1:  // Envmap (and 0x10, not drawn): cube map and its mask
			modes[4] = modes[5] = kAnisotropic;
			break;
		case 2:  // Glowmap
			modes[6] = kAnisotropic;
			break;
		case 3:  // Parallax
		case 7:  // ParallaxOcc
			modes[3] = kAnisotropic;
			break;
		case 11:  // MultilayerParallax: the cube map, its mask and the inner layer
			modes[4] = modes[5] = modes[8] = kAnisotropic;
			break;
		case 9:   // LODLand
		case 18:  // LODLandNoise
			modes[0] = modes[1] = static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kBilinear);
			break;
		default:
			break;
		}
		return modes;
	}

	void EvaluateTechnique(std::uint32_t a_passDescriptor, const TechniqueInputs& a_inputs, TechniqueConstants& a_out)
	{
		constexpr std::uint32_t kVSFogParam = VSVariable("FogParam");
		constexpr std::uint32_t kVSFogNearColor = VSVariable("FogNearColor");
		constexpr std::uint32_t kVSFogFarColor = VSVariable("FogFarColor");
		constexpr std::uint32_t kPSColourOutputClamp = PSVariable("ColourOutputClamp");

		a_out.vs.Reset();
		a_out.ps.Reset();

		const std::uint32_t technique = LightingTechniqueOf(SetupTechniqueDescriptor(a_passDescriptor));
		a_out.filterModes = TechniqueFilterModes(technique);
		if (technique == 9 || technique == 18) {  // LODLand, LODLandNoise
			// HighDetailRange with its centre absolute. The world map has no loaded land to make room for.
			constexpr std::uint32_t kWorldMap = 1u << 18;
			const auto range = (a_passDescriptor & kWorldMap) ? std::array<float, 4>{} : a_inputs.highDetailRange;
			std::memcpy(&a_out.vs.floats[LightingVSLayout().offset[kVSHighDetailRange]], range.data(), sizeof(range));
		}

		// The mask's inverse size goes to VPOSOffset.
		a_out.shadowMask = PassTakesShadowMask(a_passDescriptor);
		a_out.shadowMaskTexture = nullptr;
		if (a_out.shadowMask) {
			constexpr std::uint32_t kPSVPOSOffset = PSVariable("VPOSOffset");
			a_out.shadowMaskTexture = a_inputs.shadowMask;
			a_out.filterModes[kShadowMaskSlot] = a_inputs.shadowMaskFilter;
			if (a_inputs.shadowMaskSized) {
				float* offset = &a_out.ps.floats[LightingPSLayout().offset[kPSVPOSOffset]];
				offset[0] = a_inputs.shadowMaskInverseSize[0];
				offset[1] = a_inputs.shadowMaskInverseSize[1];
				offset[2] = 0.0f;
				offset[3] = 0.0f;
			}
		}

		if (a_inputs.fog) {
			FrameFog fog{};
			WriteFrameFog(a_inputs, fog);
			const auto& vsLayout = LightingVSLayout();
			std::memcpy(&a_out.vs.floats[vsLayout.offset[kVSFogParam]], &fog[0], 4 * sizeof(float));
			std::memcpy(&a_out.vs.floats[vsLayout.offset[kVSFogNearColor]], &fog[4], 4 * sizeof(float));
			std::memcpy(&a_out.vs.floats[vsLayout.offset[kVSFogFarColor]], &fog[8], 3 * sizeof(float));
			std::memcpy(&a_out.ps.floats[LightingPSLayout().offset[kPSFogColor]], &fog[4], 4 * sizeof(float));
		}

		float* clamp = &a_out.ps.floats[LightingPSLayout().offset[kPSColourOutputClamp]];
		for (std::uint32_t i = 0; i < 3; ++i)
			clamp[i] = a_inputs.colourClamp[i];
		clamp[3] = 0.0f;
	}
}
