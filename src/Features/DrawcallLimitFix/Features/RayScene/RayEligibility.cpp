#include "Features/DrawcallLimitFix/Features/RayScene/RayEligibility.h"

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "ShaderCache.h"

#include <array>

namespace DCLF::Features::RayScene
{
	std::string_view NameOf(Refusal a_refusal)
	{
		static constexpr std::array<std::string_view, static_cast<std::size_t>(Refusal::Count)> kNames{ "included", "in no view of its own", "draws nothing", "decal",
			"blended in first person", "particles", "second vertex stream", "not in the geometry pool", "shadow caster with holes",
			"too many geometries" };
		return kNames[static_cast<std::size_t>(a_refusal)];
	}
	std::string_view NameOf(Surface a_surface)
	{
		static constexpr std::array<std::string_view, static_cast<std::size_t>(Surface::Count)> kNames{ "solid", "blended", "effects", "water", "shadow-only",
			"first-person", "grass" };
		return kNames[static_cast<std::size_t>(a_surface)];
	}

	bool IsLive(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		return !(a_tables.objects[a_slot].flags & kObjectFree) && a_tables.objectIdentity[a_slot] != 0;
	}

	bool SeeThrough(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		const std::uint32_t flags = a_tables.objects[a_slot].flags;
		// The forward pass draws an opaque object while it fades. A ray has no partial cover, so the object stays, whole.
		const bool fading = a_slot < a_tables.featureBits.size() && (a_tables.featureBits[a_slot] & kFeatureFading);
		return !(flags & kObjectNoBindings) && ((flags & kObjectAlphaBlended) || ((flags & kObjectForward) && !fading));
	}

	Surface SurfaceOf(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		const auto& object = a_tables.objects[a_slot];
		if (object.flags & kObjectShadowOnly)
			return Surface::ShadowOnly;
		if (!(a_tables.setPhases[a_slot] & kSetMain))
			return Surface::FirstPerson;
		const std::uint32_t raster = a_tables.pipelines[object.pipelineIndex].rasterFlags;
		if (raster & kRasterWater)
			return Surface::Water;
		const bool seeThrough = SeeThrough(a_tables, a_slot);
		// An effect's shader mixes its alpha from more than the texture, so the holes a ray finds are not quite the raster's.
		if ((raster & kRasterEffect) && (seeThrough || (object.flags & kObjectAlphaTest)))
			return Surface::Effect;
		return seeThrough ? Surface::Blended : Surface::Solid;
	}

	Refusal Classify(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		const auto& object = a_tables.objects[a_slot];
		const std::uint32_t flags = object.flags;
		// An object with no bindings has no valid pipeline index, so every rule that reads one leaves shadow casters out.
		const bool shadowOnly = (flags & kObjectShadowOnly) != 0;
		if ((flags & kObjectVolumetricOnly) || (!shadowOnly && ((flags & kObjectNoBindings) || !(a_tables.setPhases[a_slot] & (kSetMain | FirstPerson::kSetFirstPerson)))))
			return Refusal::NotDrawn;
		if (object.geometryIndex >= a_tables.geometries.size() || (!shadowOnly && object.pipelineIndex >= a_tables.pipelines.size()))
			return Refusal::NoDraw;
		if (a_tables.skinPartitions[a_slot] == kNoPartitions)
			return Refusal::NoDraw;
		bool draws = false;
		ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) { draws = draws || a_tables.geometries[a_geometry].indexCount >= 3; });
		if (!draws)
			return Refusal::NoDraw;
		if (shadowOnly) {
			if (flags & kObjectAlphaTest)
				return Refusal::ShadowCutout;
		} else {
			if (flags & kObjectDecal)
				return Refusal::Decal;
			const std::uint32_t raster = a_tables.pipelines[object.pipelineIndex].rasterFlags;
			if ((raster & kRasterParticleShader) || ((flags & kObjectPaletteBlock) && (raster & kRasterEffect) && !BlendsBones(a_tables, a_slot)))
				return Refusal::Particles;
			if (SeeThrough(a_tables, a_slot) && SurfaceOf(a_tables, a_slot) == Surface::FirstPerson)
				return Refusal::BlendedHands;
		}
		if (const std::uint32_t row = a_tables.streamRow[a_slot]; row != kNoStreamRow) {
			bool held = row < a_tables.streamRows.size() && a_tables.streamRows[row].first != Api::VertexStreamRow::kNoFirst;
			ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) { held = held && VerticesOf(a_tables.geometries[a_geometry]) <= a_tables.streamRows[row].count; });
			if (!held)
				return Refusal::VertexStream;
		}
		// The ranges of a rigid shape name the same two buffers. A structure reads both, so all of them must be pooled, and the same. A skin's
		// partitions may have buffers of their own.
		const bool deformed = IsDeformed(a_tables, a_slot);
		const auto& first = a_tables.geometryImports[object.geometryIndex];
		bool pooled = true;
		ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) {
			const auto& import = a_tables.geometryImports[a_geometry];
			pooled = pooled && import.vertexOwner && import.indexOwner && GpuResources::RangeOf(import.vertexOwner) && GpuResources::RangeOf(import.indexOwner) &&
			         (deformed || (GpuResources::ContentsOf(import.vertexOwner) == GpuResources::ContentsOf(first.vertexOwner) &&
									  GpuResources::ContentsOf(import.indexOwner) == GpuResources::ContentsOf(first.indexOwner)));
		});
		if (!pooled)
			return Refusal::NotPooled;
		return Refusal::None;
	}

	bool Sways(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		// The wind's rows are made for the main view's objects.
		const std::uint32_t flags = a_tables.objects[a_slot].flags;
		return !(flags & kObjectNoBindings) && (flags & TreeWind::kObjectTreeAnim);
	}

	bool IsLodLand(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		using Technique = SIE::ShaderCache::LightingShaderTechniques;
		if (a_tables.objects[a_slot].flags & kObjectNoBindings)
			return false;
		const auto& pipeline = a_tables.pipelines[a_tables.objects[a_slot].pipelineIndex];
		const auto technique = static_cast<Technique>((pipeline.pixelDescriptor >> 24) & 0x3F);
		return !(pipeline.rasterFlags & (kRasterEffect | kRasterParticleShader | kRasterWater)) && (technique == Technique::LODLand || technique == Technique::LODLandNoise);
	}

	bool IsDeformed(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		return a_tables.streamRow[a_slot] != kNoStreamRow || (a_tables.objects[a_slot].flags & kObjectPaletteBlock) || IsLodLand(a_tables, a_slot);
	}

	bool BlendsBones(const SceneTables& a_tables, std::uint32_t a_slot)
	{
		// EffectFlag::Skinned in EffectConstants.h.
		constexpr std::uint32_t kEffectSkinned = 1u << 3;
		// Of the Utility technique a shadow caster is drawn with.
		constexpr std::uint32_t kShadowSkinned = 1u << 2;
		const auto& object = a_tables.objects[a_slot];
		if (object.flags & kObjectNoBindings)
			return (object.flags & kObjectPaletteBlock) && a_tables.boneRows[a_slot] >= 3 && (a_tables.shadowTechnique[a_slot] & kShadowSkinned);
		const auto& pipeline = a_tables.pipelines[object.pipelineIndex];
		const auto skinned = (pipeline.rasterFlags & kRasterEffect) ? kEffectSkinned : static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Skinned);
		return (object.flags & kObjectPaletteBlock) && a_tables.boneRows[a_slot] >= 3 && (pipeline.vertexDescriptor & skinned);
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

	GeometryKey OwnKeyOf(const SceneTables& a_tables, std::uint32_t a_slot, std::vector<IndexRange>& a_ranges)
	{
		GeometryKey key{ .indexContents = a_slot, .owner = a_tables.objectIdentity[a_slot] };
		struct Part
		{
			std::uint64_t vertices = 0, indices = 0;
			IndexRange range;
		};
		std::vector<Part> parts;
		a_ranges.clear();
		ForEachRange(a_tables, a_slot, [&](std::uint32_t a_geometry) {
			const auto& drawn = a_tables.geometries[a_geometry];
			if (drawn.indexCount < 3)
				return;
			const auto& own = a_tables.geometryImports[a_geometry];
			parts.push_back({ GpuResources::ContentsOf(own.vertexOwner), GpuResources::ContentsOf(own.indexOwner), { drawn.firstIndex, drawn.indexCount } });
			a_ranges.push_back(parts.back().range);
			key.indexCount += drawn.indexCount;
			key.vertexCount += drawn.vertexCount;
		});
		key.vertexContents = ankerl::unordered_dense::detail::wyhash::hash(parts.data(), parts.size() * sizeof(Part));
		return key;
	}

	GeometryKey KeyOf(const SceneTables& a_tables, std::uint32_t a_slot, std::vector<IndexRange>& a_ranges)
	{
		const auto slot = a_tables.objects[a_slot].geometryIndex;
		const auto& geometry = a_tables.geometries[slot];
		const auto& import = a_tables.geometryImports[slot];
		if (IsDeformed(a_tables, a_slot))
			return OwnKeyOf(a_tables, a_slot, a_ranges);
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
