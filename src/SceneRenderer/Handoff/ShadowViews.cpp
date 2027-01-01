#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

#include <algorithm>

#include "Deferred.h"

namespace SceneRenderer
{
	namespace
	{
		constexpr std::uint64_t Bit(std::uint32_t a_bit)
		{
			return std::uint64_t(1) << a_bit;
		}
	}

	std::uint32_t UtilityShaderDecl(std::uint64_t a_flags)
	{
		// The engine's function reads only the property's flags too, and is never 0.
		std::uint32_t decl = (a_flags & 0x1000) ? 0x2u : 0x1Au;
		if (a_flags & 0x2)
			decl |= 0x4;
		if (a_flags & 0x20'0000'0000ull)
			decl |= 0x1;
		if (a_flags & (0x4000ull | 0x4000'0000'0000ull))
			decl |= 0x20;
		if (a_flags & 0x2'0000'0000ull)
			decl |= 0x100;
		if (a_flags & 0x2'0000ull)
			decl |= 0x40;
		if (a_flags & 0x2000'0000'0000'0000ull)
			decl |= 1u << 26;
		return decl;
	}

	ShadowReject ShadowCasterReject(const SceneCapture::LeafView& a_leaf)
	{
		const auto* lighting = SceneCapture::LeafView::Lighting(a_leaf.property);
		if (!lighting || !a_leaf.geometry)
			return ShadowReject::NotLighting;
		return ShadowCasterReject(lighting->flags, a_leaf.Type(), a_leaf.AlphaBlending(), lighting->materialAlpha);
	}

	ShadowReject ShadowCasterReject(std::uint64_t a_flags, std::uint8_t a_type, bool a_blended, float a_materialAlpha)
	{
		if (IsLodObject(a_flags, a_type) || IsLodLand(a_flags, a_type))
			return ShadowReject::Lod;
		if (LineGeometryType(a_type))
			return ShadowReject::Lines;
		const bool decal = (a_flags & (Bit(26) | Bit(27))) != 0;
		const bool decalLike = decal && (a_flags & Bit(18));
		if (decal && !(decalLike && (a_flags & Bit(32)) && a_blended))
			return decalLike ? ShadowReject::DecalNoZWrite : ShadowReject::DecalPointLight;
		if (a_materialAlpha < 1.0f)
			return ShadowReject::Faded;
		if (a_flags & 0x8004ull)
			return ShadowReject::Refraction;
		if (a_blended && !decalLike)
			return ShadowReject::AlphaBlended;
		// The engine keeps some for its volumetric lighting copy.
		if (!(a_flags & Bit(9)))
			return ShadowReject::NoCastShadows;
		return ShadowReject::None;
	}

	bool CastsNoShadow(const SceneCapture::LeafView& a_leaf)
	{
		const auto* lighting = SceneCapture::LeafView::Lighting(a_leaf.property);
		if (!lighting || !a_leaf.geometry)
			return false;
		// The material's alpha can change.
		return ShadowCasterReject(lighting->flags, a_leaf.Type(), a_leaf.AlphaBlending(), 1.0f) != ShadowReject::None;
	}

	std::uint32_t ShadowUtilityTechnique(const SceneCapture::LeafView& a_leaf)
	{
		const auto* lighting = SceneCapture::LeafView::Lighting(a_leaf.property);
		if (!lighting || !a_leaf.geometry)
			return 0;
		// Without a skin instance it is a rigid shape, as in the main view (DeriveLightingDescriptors).
		constexpr std::uint64_t kSkinnedFlag = 0x2;
		return ShadowUtilityTechnique(a_leaf.Skinned() ? lighting->flags : lighting->flags & ~kSkinnedFlag, a_leaf.AlphaTesting());
	}

	std::uint32_t ShadowUtilityTechnique(std::uint64_t a_flags, bool a_alphaTesting)
	{
		std::uint32_t technique = UtilityShaderDecl(a_flags);
		if (a_alphaTesting)
			technique |= 0x80;
		if (a_flags & (Bit(34) | Bit(63)))
			technique |= 0x8000000;
		if (a_flags & (Bit(26) | Bit(27)))
			technique |= 0x20080;
		return technique;
	}

	std::vector<std::uint32_t> AllShadowUtilityTechniques()
	{
		// A flag for each test in UtilityShaderDecl, ShadowUtilityTechnique and ShadowCasterReject. Keep it in step with them. One stands for
		// both where a test reads either of two. kCastShadows is always set, since without it nothing casts.
		constexpr std::uint64_t kLodLandscape = Bit(33);
		constexpr std::uint64_t kTested[] = { 0x1000, 0x2, Bit(37), 0x4000'0000'0000ull, kLodLandscape, Bit(17), Bit(61), Bit(34), Bit(26), Bit(18), Bit(32),
			0x4, 0x8000 };
		constexpr std::uint32_t kCombinations = 1u << std::size(kTested);
		constexpr std::uint8_t kTriShape = static_cast<std::uint8_t>(RE::BSGeometry::Type::kTriShape);
		constexpr std::uint8_t kSubIndexTriShape = static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexTriShape);
		std::vector<std::uint32_t> techniques;
		for (std::uint32_t combination = 0; combination < kCombinations; ++combination) {
			std::uint64_t flags = Bit(9);
			for (std::size_t i = 0; i < std::size(kTested); ++i)
				if (combination & (1u << i))
					flags |= kTested[i];
			for (const std::uint8_t type : { kTriShape, kSubIndexTriShape }) {
				// Only terrain LOD chunks carry the flag, and they are BSTriShapes.
				if ((flags & kLodLandscape) && type != kTriShape)
					continue;
				for (const bool blended : { false, true }) {
					if (ShadowCasterReject(flags, type, blended, 1.0f) != ShadowReject::None)
						continue;
					for (const bool alphaTesting : { false, true })
						techniques.push_back(ShadowUtilityTechnique(flags, alphaTesting));
				}
			}
		}
		std::ranges::sort(techniques);
		const auto [first, last] = std::ranges::unique(techniques);
		techniques.erase(first, last);
		return techniques;
	}

	std::uint32_t ShadowModeBits(std::uint32_t a_renderMode)
	{
		switch (a_renderMode) {
		case 0xC:
			return 0x2000;  // RenderDepth, the main Z-prepass
		case 0xE:
			return 0xC000;
		case 0xF:
			return 0x14000;
		default:
			return 0x4000;
		}
	}
}
