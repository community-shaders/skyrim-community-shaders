#include "SceneRenderer/Shading/MaterialSources.h"
#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/MaterialPort.h"

#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

#include "Globals.h"
#include "ShaderCache.h"

namespace SceneRenderer::MaterialSources
{
	namespace
	{
		constexpr std::uint32_t kCharacterLight = 1u << 22;  // a pass descriptor bit
		constexpr std::uint32_t kCharacterLightSlot = 11;

		void CopyFloats(const std::vector<std::uint32_t>& a_positions, const ConstantBlock& a_from, ConstantBlock& a_to)
		{
			for (const auto position : a_positions)
				if (a_to.Written(position) && a_from.Written(position))
					a_to.floats[position] = a_from.floats[position];
		}
	}

	void KeepFrameVariables(const MaterialRecord& a_from, MaterialRecord& a_to)
	{
		if (a_to.kind != a_from.kind)
			return;
		const auto& space = Extensions::MaterialSpaceOf(a_to.kind);
		CopyFloats(space.frameVSFloats, a_from.vs, a_to.vs);
		CopyFloats(space.framePSFloats, a_from.ps, a_to.ps);
	}

	void StripFrameViews(MaterialRecord& a_record, std::uint32_t a_passDescriptor)
	{
		if ((a_passDescriptor & kCharacterLight) && a_record.kind == kMaterialKindLighting)
			a_record.textures[kCharacterLightSlot] = nullptr;
	}

	bool FrameCharacterLight(std::uint32_t a_passDescriptor)
	{
		return (a_passDescriptor & kCharacterLight) != 0;
	}

	std::uint32_t CubeSlots(std::uint8_t a_kind, std::uint32_t a_passDescriptor)
	{
		if (a_kind != kMaterialKindLighting)
			return Extensions::PortRules(a_kind).cubeSlots;
		// Lighting's t4 is the environment map of these techniques and a 2D texture of the others.
		using Technique = SIE::ShaderCache::LightingShaderTechniques;
		const auto technique = SIE::ShaderCache::GetLightingTechnique(a_passDescriptor);
		return technique == Technique::Envmap || technique == Technique::MultilayerParallax || technique == Technique::Eye ? 1u << 4 : 0u;
	}
}
