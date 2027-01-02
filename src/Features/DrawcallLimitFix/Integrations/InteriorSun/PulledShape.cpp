#include "Features/DrawcallLimitFix/Integrations/InteriorSun/PulledShape.h"

#include "EnginePorts/Textures/GpuTextures.h"

namespace DCLF::Integrations::InteriorSun
{
	void ShapeList::Update(const SceneTables& a_tables, std::uint32_t a_featureBit)
	{
		const std::array<std::uint64_t, 3> now{ a_tables.changeLog.End(), a_tables.geometryLog.End(), a_tables.materialLog.End() };
		if (shapes && now == listed)
			return;
		listed = now;
		marked = 0;
		auto found = std::make_shared<Shapes>();
		if (shapes)
			found->reserve(shapes->size() + 16);
		for (std::uint32_t o = 0; o < a_tables.featureBits.size(); ++o) {
			if (!(a_tables.featureBits[o] & a_featureBit))
				continue;
			++marked;
			const auto& object = a_tables.objects[o];
			if (object.flags & (kObjectNoBindings | kObjectPaletteBlock) || object.geometryIndex >= a_tables.geometries.size() ||
				object.materialIndex >= a_tables.materials.size())
				continue;
			const auto& geometry = a_tables.geometries[object.geometryIndex];
			if (!geometry.vertexRef || !geometry.indexRef || !geometry.indexCount)
				continue;
			constexpr std::uint32_t kLook = kObjectAlphaTest | kObjectTwoSided | (0xFFu << kObjectAlphaThresholdShift);
			found->push_back({ o, object.geometryIndex, object.materialIndex, object.flags & kLook, a_tables.objectGeometry[o] });
		}
		if (!shapes || *found != *shapes)
			shapes = std::move(found);
	}

	PulledShape PullOf(const SceneTables& a_tables, const Shape& a_shape, std::uint32_t a_placements)
	{
		const auto& geometry = a_tables.geometries[a_shape.geometryIndex];
		PulledShape pulled;
		pulled.vertexAddress = geometry.vertexRef;
		pulled.indexAddress = geometry.indexRef;
		pulled.vertexLayout[0] = static_cast<std::uint32_t>(geometry.vertexDesc);
		pulled.vertexLayout[1] = static_cast<std::uint32_t>(geometry.vertexDesc >> 32);
		pulled.vertexStride = geometry.vertexStride;
		pulled.firstIndex = geometry.firstIndex;
		pulled.placements = a_placements;
		pulled.objectIndex = a_shape.slot;
		return pulled;
	}

	Bound BindTexture(const SceneTables& a_tables, const Shape& a_shape, ID3D11ShaderResourceView* a_texture, PulledShape& a_out, std::vector<std::shared_ptr<const void>>& a_owners)
	{
		auto& textures = GpuTextures::Get();
		GpuTextures::Binding texture;
		const auto resolved = textures.ResolveBinding(a_texture).Take(texture);
		if (resolved.Waits())
			return Bound::Waits;
		if (!resolved.Ready())
			return Bound::Impossible;
		texture = textures.OfKind(std::move(texture), GpuTextures::ViewKind::Texture2D);
		// A lighting material leaves its diffuse filter to the technique, which sets anisotropic.
		auto sampler = textures.SamplerBinding(a_tables.materials[a_shape.materialIndex].addressModes[0], static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kAnisotropic));
		if (!texture || !sampler)
			return Bound::Impossible;
		a_out.texture = texture.index;
		a_out.sampler = sampler.index;
		a_owners.push_back(std::move(texture.owner));
		a_owners.push_back(std::move(sampler.owner));
		return Bound::Made;
	}
}
