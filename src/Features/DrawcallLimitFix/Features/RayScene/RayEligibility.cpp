#include "Features/DrawcallLimitFix/Features/RayScene/RayEligibility.h"

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "ShaderCache.h"

#include <array>

namespace DCLF::Features::RayScene
{
	std::string_view NameOf(Refusal a_refusal)
	{
		static constexpr std::array<std::string_view, static_cast<std::size_t>(Refusal::Count)> kNames{ "included", "not in the main view", "draws nothing", "blended",
			"skinned or particles", "tree animation", "LOD land", "second vertex stream", "not in the geometry pool", "several LOD ranges", "alpha tested effect",
			"too many geometries" };
		return kNames[static_cast<std::size_t>(a_refusal)];
	}

	bool IsLive(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		return !(a_tables.objects[a_slot].flags & kObjectFree) && a_tables.objectIdentity[a_slot] != 0;
	}

	Refusal Classify(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		using Technique = SIE::ShaderCache::LightingShaderTechniques;
		const auto& object = a_tables.objects[a_slot];
		const std::uint32_t flags = object.flags;
		// An object with no bindings has no valid pipeline index, so this comes before every rule that reads one.
		if ((flags & (kObjectNoBindings | kObjectShadowOnly | kObjectVolumetricOnly)) || !(a_tables.setPhases[a_slot] & kSetMain))
			return Refusal::NotMainView;
		if (object.geometryIndex >= a_tables.geometries.size() || object.pipelineIndex >= a_tables.pipelines.size())
			return Refusal::NoDraw;
		const auto& geometry = a_tables.geometries[object.geometryIndex];
		const std::uint32_t partitions = a_tables.skinPartitions[a_slot];
		if (partitions == kNoPartitions || geometry.indexCount < 3)
			return Refusal::NoDraw;
		if (flags & (kObjectForward | kObjectDecal | kObjectAlphaBlended))
			return Refusal::Blended;
		if (flags & kObjectPaletteBlock)
			return Refusal::PaletteVertices;
		if (flags & TreeWind::kObjectTreeAnim)
			return Refusal::TreeAnimation;
		const auto& pipeline = a_tables.pipelines[object.pipelineIndex];
		// The depth pass leaves water out, and it shows what is behind it.
		if (pipeline.rasterFlags & kRasterWater)
			return Refusal::Blended;
		const auto technique = static_cast<Technique>((pipeline.pixelDescriptor >> 24) & 0x3F);
		if (!(pipeline.rasterFlags & (kRasterEffect | kRasterParticleShader)) &&
			(technique == Technique::LODLand || technique == Technique::LODLandNoise))
			return Refusal::LodLand;
		if (a_tables.streamRow[a_slot] != kNoStreamRow)
			return Refusal::VertexStream;
		const auto& import = a_tables.geometryImports[object.geometryIndex];
		if (!import.vertexOwner || !import.indexOwner || !GpuResources::RangeOf(import.vertexOwner) || !GpuResources::RangeOf(import.indexOwner))
			return Refusal::NotPooled;
		if ((partitions & kPartitionChain) && (partitions & kPartitionChainCount) != 1)
			return Refusal::LodRanges;
		if ((flags & kObjectAlphaTest) && (pipeline.rasterFlags & (kRasterEffect | kRasterParticleShader)))
			return Refusal::EffectCutout;
		return Refusal::None;
	}

	GeometryKey KeyOf(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		const auto slot = a_tables.objects[a_slot].geometryIndex;
		const auto& geometry = a_tables.geometries[slot];
		const auto& import = a_tables.geometryImports[slot];
		return { GpuResources::ContentsOf(import.vertexOwner), GpuResources::ContentsOf(import.indexOwner), geometry.firstIndex, geometry.indexCount, geometry.vertexCount,
			geometry.vertexStride };
	}
}
