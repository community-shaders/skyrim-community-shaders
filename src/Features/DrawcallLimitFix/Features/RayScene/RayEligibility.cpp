#include "Features/DrawcallLimitFix/Features/RayScene/RayEligibility.h"

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "ShaderCache.h"

#include <array>

namespace DCLF::Features::RayScene
{
	namespace
	{
		/** @brief The geometry slots a rigid object draws: its own, or those of an object LOD shape's shown ranges (kPartitionChain). */
		template <class F>
		void ForEachRange(const SceneTables& a_tables, std::uint32_t a_slot, F&& a_visit)
		{
			const std::uint32_t partitions = a_tables.skinPartitions[a_slot];
			std::uint32_t geometry = a_tables.objects[a_slot].geometryIndex;
			for (std::uint32_t left = (partitions & kPartitionChain) ? partitions & kPartitionChainCount : 1; left && geometry < a_tables.geometries.size(); --left) {
				a_visit(geometry);
				geometry = a_tables.geometries[geometry].nextPartition;
			}
		}
	}

	std::string_view NameOf(Refusal a_refusal)
	{
		static constexpr std::array<std::string_view, static_cast<std::size_t>(Refusal::Count)> kNames{ "included", "not in the main view", "draws nothing", "blended",
			"skinned or particles", "tree animation", "LOD land", "second vertex stream", "not in the geometry pool", "alpha tested effect",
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
		if (a_tables.skinPartitions[a_slot] == kNoPartitions)
			return Refusal::NoDraw;
		bool draws = false;
		ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) { draws = draws || a_tables.geometries[a_geometry].indexCount >= 3; });
		if (!draws)
			return Refusal::NoDraw;
		// The forward pass draws an opaque object while it fades. A ray has no partial cover, so the object stays, whole.
		const bool fading = a_slot < a_tables.featureBits.size() && (a_tables.featureBits[a_slot] & kFeatureFading);
		if ((flags & (kObjectDecal | kObjectAlphaBlended)) || ((flags & kObjectForward) && !fading))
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
		// The ranges of one shape name the same two buffers. A structure reads both, so all of them must be pooled, and the same.
		const auto& first = a_tables.geometryImports[object.geometryIndex];
		bool pooled = true;
		ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) {
			const auto& import = a_tables.geometryImports[a_geometry];
			pooled = pooled && import.vertexOwner && import.indexOwner && GpuResources::RangeOf(import.vertexOwner) && GpuResources::RangeOf(import.indexOwner) &&
			         GpuResources::ContentsOf(import.vertexOwner) == GpuResources::ContentsOf(first.vertexOwner) &&
			         GpuResources::ContentsOf(import.indexOwner) == GpuResources::ContentsOf(first.indexOwner);
		});
		if (!pooled)
			return Refusal::NotPooled;
		if ((flags & kObjectAlphaTest) && (pipeline.rasterFlags & (kRasterEffect | kRasterParticleShader)))
			return Refusal::EffectCutout;
		return Refusal::None;
	}

	bool FadesOnly(const Api::LightingJoinView& a_view)
	{
		return a_view.property.materialAlpha >= 1.0f && !a_view.leaf.AlphaBlending() && BlendFading(a_view.leaf, &a_view.property) &&
		       Extensions::ObjectClassOn(Api::ObjectClass::Forward);
	}

	bool DrawsAnyOf(const SceneTables& a_tables, std::uint32_t a_slot, const std::vector<std::uint8_t>& a_written)
	{
		bool found = false;
		ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) { found = found || (a_geometry < a_written.size() && a_written[a_geometry]); });
		return found;
	}

	bool IsObjectLodShape(const Api::LightingJoinView& a_view) { return a_view.leaf.Type() == static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexTriShape); }

	bool IsObjectLod(const SceneTables& a_tables, std::uint32_t a_slot) { return (a_tables.featureBits[a_slot] & kFeatureObjectLod) != 0; }

	GeometryKey KeyOf(const SceneTables& a_tables, std::uint32_t a_slot, std::vector<IndexRange>& a_ranges)
	{
		const auto slot = a_tables.objects[a_slot].geometryIndex;
		const auto& geometry = a_tables.geometries[slot];
		const auto& import = a_tables.geometryImports[slot];
		GeometryKey key{ GpuResources::ContentsOf(import.vertexOwner), GpuResources::ContentsOf(import.indexOwner), 0, 0, geometry.vertexCount,
			geometry.vertexStride };
		a_ranges.clear();
		ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) {
			const auto& drawn = a_tables.geometries[a_geometry];
			if (drawn.indexCount < 3)
				return;
			a_ranges.push_back({ drawn.firstIndex, drawn.indexCount });
			key.indexCount += drawn.indexCount;
		});
		key.firstIndex = a_ranges.empty() ? 0 : a_ranges.front().first;
		if (a_ranges.size() > 1)
			key.rangesHash = ankerl::unordered_dense::detail::wyhash::hash(a_ranges.data(), a_ranges.size() * sizeof(IndexRange));
		return key;
	}
}
