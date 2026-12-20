// ConstantEvaluator.h's layouts, and SetupTechnique's port: SampleTechniqueInputs at the frame's start, and the pure EvaluateTechnique.

#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/EngineAccess/RenderThreadBudget.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "RenderGraph/Frame/Variables.h"

#include <array>
#include <cstring>
#include <string>

#include <ankerl/unordered_dense.h>

#include "FrameAnnotations.h"
#include "State.h"

namespace SceneRenderer
{
	namespace
	{
		// Lighting variables larger than 4 floats and the ones nothing reads. World, PreviousWorld, TextureProj and DirectionalAmbient are float3x4.
		// Bones never needs real storage, and the point light arrays are unused with Light Limit Fix.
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
		// Kind 0, BSLightingShader's space, and the rules Core's Lighting paths take.
		static const Api::MaterialPortContribution lighting{
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Lighting),
			.vs = { .variables = kLightingVSVariables, .sized = kLightingVSSized, .scratch = kLightingVSScratch, .groups = { kVSGroups[0], kVSGroups[1], kVSGroups[2] },
				.first = { kVSFirstVariable[0], kVSFirstVariable[1], kVSFirstVariable[2] } },
			.ps = { .variables = kLightingPSVariables, .sized = kLightingPSSized, .scratch = kLightingPSScratch, .groups = { kPSGroups[0], kPSGroups[1], kPSGroups[2] },
				.first = { kPSFirstVariable[0], kPSFirstVariable[1], kPSFirstVariable[2] } },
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
		// The loaded grid's centre and half extents (0x142033094, written by FUN_141480ab0), less 15 units in z and w (0x141ad28d0).
		// SetupTechnique also subtracts posAdjust from the centre. DCLF's vertex shader subtracts its own eye, so this only changes with the grid.
		static const REL::Relocation<const float*> highDetailRange{ REL::Offset(Engine::Address::kHighDetailRange) };
		static const REL::Relocation<const float*> margin{ REL::Offset(Engine::Address::kHighDetailMargin) };
		const float* range = highDetailRange.get();
		in.highDetailRange = { range[0], range[1], range[2] - *margin.get(), range[3] - *margin.get() };
		// The shadow mask in t14: its view, its filter, point unless iShadowMaskQuarter is 4, and its inverse size.
		if (auto* renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer)) {
			const auto& target = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kSHADOW_MASK];
			in.shadowMask = reinterpret_cast<ID3D11ShaderResourceView*>(target.SRV);
			if (target.texture) {
				D3D11_TEXTURE2D_DESC desc{};
				reinterpret_cast<ID3D11Texture2D*>(target.texture)->GetDesc(&desc);
				// With the world at the render size the graph's mask is the adopted revision's, which the engine's object does not follow.
				if (::RenderGraph::Frame::Vars::WorldAtRender()) {
					const auto shape = ::RenderGraph::Frame::Vars::Written(::RenderGraph::Frame::Vars::EngineTargetShapes()).colours[RE::RENDER_TARGETS::kSHADOW_MASK];
					desc.Width = shape.width;
					desc.Height = shape.height;
				}
				in.shadowMaskSized = desc.Width && desc.Height;
				if (in.shadowMaskSized)
					in.shadowMaskInverseSize = { 1.0f / static_cast<float>(desc.Width), 1.0f / static_cast<float>(desc.Height) };
			}
		}
		static RE::Setting* quarter = CS_ENGINE_READ(Ini, CapturePoint, RE::GetINISetting("iShadowMaskQuarter:Display"));
		in.shadowMaskFilter = (quarter && quarter->GetInteger() != 4) ? 1u : 0u;
		// Fog from the current scene graph's fog property.
		const auto& shaderState = CS_ENGINE_READ(ShaderManagerState, CapturePoint, RE::BSShaderManager::State::GetSingleton());
		SampleFog(shaderState.shadowSceneNode[shaderState.sceneGraph], in);
		in.invFrameBufferRange = shaderState.invFrameBufferRange;
		// ColourOutputClamp from the fLightingOutputColourClamp* settings, copied when the shader is created.
		static RE::Setting* clampSettings[3] = {
			CS_ENGINE_READ(Ini, CapturePoint, RE::GetINISetting("fLightingOutputColourClampPostLit:General")),
			CS_ENGINE_READ(Ini, CapturePoint, RE::GetINISetting("fLightingOutputColourClampPostEnv:General")),
			CS_ENGINE_READ(Ini, CapturePoint, RE::GetINISetting("fLightingOutputColourClampPostSpec:General")),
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

	void EvaluateTechnique(std::uint32_t a_passDescriptor, const TechniqueInputs& a_inputs, TechniqueConstants& a_out)
	{
		constexpr std::uint32_t kVSFogParam = 13;
		constexpr std::uint32_t kVSFogNearColor = 14;
		constexpr std::uint32_t kVSFogFarColor = 15;
		constexpr std::uint32_t kPSColourOutputClamp = 20;
		constexpr auto kAnisotropic = static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kAnisotropic);

		a_out.vs.Reset();
		a_out.ps.Reset();
		a_out.filterModes.fill(kUnwrittenFilterMode);

		// Sampler filter modes: diffuse and normal always, then per technique.
		const std::uint32_t technique = (SetupTechniqueDescriptor(a_passDescriptor) >> 24) & 0x3f;
		a_out.filterModes[0] = a_out.filterModes[1] = kAnisotropic;
		switch (technique) {
		case 1:  // Envmap (and 0x10, not drawn): cube map and its mask
			a_out.filterModes[4] = a_out.filterModes[5] = kAnisotropic;
			break;
		case 2:  // Glowmap
			a_out.filterModes[6] = kAnisotropic;
			break;
		case 3:  // Parallax
		case 7:  // ParallaxOcc
			a_out.filterModes[3] = kAnisotropic;
			break;
		case 11:  // MultilayerParallax: the cube map, its mask and the inner layer
			a_out.filterModes[4] = a_out.filterModes[5] = a_out.filterModes[8] = kAnisotropic;
			break;
		case 9:   // LODLand
		case 18:  // LODLandNoise
		{
			// Bilinear diffuse and normal, and HighDetailRange with its centre absolute.
			constexpr auto kBilinear = static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kBilinear);
			a_out.filterModes[0] = a_out.filterModes[1] = kBilinear;
			std::memcpy(&a_out.vs.floats[LightingVSLayout().offset[kVSHighDetailRange]], a_inputs.highDetailRange.data(), sizeof(a_inputs.highDetailRange));
			break;
		}
		default:
			break;
		}

		// Shadowed directional or shadow-casting point lights with DefShadow bind the clamped shadow mask in t14 and its inverse size in VPOSOffset.
		const bool shadowLights = (a_passDescriptor & (1u << 13)) || (a_passDescriptor & 0x1c0u);
		a_out.shadowMask = shadowLights && (a_passDescriptor & (1u << 14));
		a_out.shadowMaskTexture = nullptr;
		if (a_out.shadowMask) {
			constexpr std::uint32_t kPSVPOSOffset = 11;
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

		// Fog from the scene graph's fog property, as sampled.
		if (a_inputs.fog) {
			const auto& vsLayout = LightingVSLayout();
			const auto& psLayout = LightingPSLayout();
			float* param = &a_out.vs.floats[vsLayout.offset[kVSFogParam]];
			if (a_inputs.fogFar != 0.0f || a_inputs.fogNear != 0.0f) {
				const float inverseRange = 1.0f / (a_inputs.fogFar - a_inputs.fogNear);
				param[0] = inverseRange * a_inputs.fogNear;
				param[1] = inverseRange;
				param[2] = a_inputs.fogPower;
				param[3] = a_inputs.fogClamp;
			} else {
				param[0] = 5000000.0f;
				param[1] = 0.1f;
				param[2] = 1.0f;
				param[3] = 0.0f;
			}
			const float nearColor[4] = { a_inputs.fogNearColor[0], a_inputs.fogNearColor[1], a_inputs.fogNearColor[2], a_inputs.invFrameBufferRange };
			std::memcpy(&a_out.vs.floats[vsLayout.offset[kVSFogNearColor]], nearColor, sizeof(nearColor));
			std::memcpy(&a_out.ps.floats[psLayout.offset[kPSFogColor]], nearColor, sizeof(nearColor));
			// The engine leaves FogFarColor's w as whatever was on its stack.
			float* farColor = &a_out.vs.floats[vsLayout.offset[kVSFogFarColor]];
			farColor[0] = a_inputs.fogFarColor[0];
			farColor[1] = a_inputs.fogFarColor[1];
			farColor[2] = a_inputs.fogFarColor[2];
		}

		// ColourOutputClamp from the settings, copied when the shader is created.
		float* clamp = &a_out.ps.floats[LightingPSLayout().offset[kPSColourOutputClamp]];
		for (std::uint32_t i = 0; i < 3; ++i)
			clamp[i] = a_inputs.colourClamp[i];
		clamp[3] = 0.0f;
	}
}
