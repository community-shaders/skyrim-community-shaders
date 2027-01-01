#pragma once

#include <cstdint>
#include <vector>

namespace RE
{
	class BSGeometry;
	class BSShaderProperty;
}

namespace SceneRenderer::SceneCapture
{
	struct LeafView;
}

namespace SceneRenderer
{
	/** @brief Why GetRenderPasses_ShadowMapOrMask would register no shadow-map pass. None means a caster. It must never reject a caster the engine registers. */
	enum class ShadowReject : std::uint8_t
	{
		None,
		NotLighting,
		Faded,         // material->materialAlpha < 1. The fade node's share is the GPU's
		Refraction,    // kTempRefraction (2) or kRefraction (15)
		AlphaBlended,  // outside the decal exception
		// A decal (kDecal 26, kDynamicDecal 27) without kZBufferWrite (32), bit 18 and alpha blending together. The sun's and spot lights'
		// accumulators drop it in AE 106576 before asking for a pass.
		DecalNoZWrite,
		NoCastShadows,  // kCastShadows clear
		// A DecalNoZWrite decal without bit 18. By AE 106576 a paraboloid light would cast it, but DCLF does not draw it, and
		// Features/Shadows/Local reports one if a scene ever registers it.
		DecalPointLight,
		// Object and terrain LOD. No shadow cull reaches the LOD root.
		Lod,
		Lines,  // a line list. The shadow pipelines draw triangles
		Count
	};

	/** @brief A BSSubIndexTriShape whose Lighting property has the LOD object flags. */
	inline bool IsLodObject(std::uint64_t a_flags, std::uint8_t a_type)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		return a_type == static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexTriShape) &&
		       (a_flags & (static_cast<std::uint64_t>(Flag::kLODObjects) | static_cast<std::uint64_t>(Flag::kHDLODObjects)));
	}
	inline bool IsLodObject(const RE::BSLightingShaderProperty& a_property, const RE::BSGeometry& a_geometry)
	{
		return IsLodObject(a_property.flags.underlying(), static_cast<std::uint8_t>(const_cast<RE::BSGeometry&>(a_geometry).GetType().get()));
	}

	/** @brief A BSTriShape whose Lighting property has the LOD landscape flag. */
	inline bool IsLodLand(std::uint64_t a_flags, std::uint8_t a_type)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		return a_type == static_cast<std::uint8_t>(RE::BSGeometry::Type::kTriShape) && (a_flags & static_cast<std::uint64_t>(Flag::kLODLandscape));
	}
	inline bool IsLodLand(const RE::BSLightingShaderProperty& a_property, const RE::BSGeometry& a_geometry)
	{
		return IsLodLand(a_property.flags.underlying(), static_cast<std::uint8_t>(const_cast<RE::BSGeometry&>(a_geometry).GetType().get()));
	}

	/**
	 * @brief Whether a geometry draws with no motion of its own. BSLightingShader::SetupGeometry (AE 107300) takes the current transform for the
	 * previous one in the LOD techniques, since a placed terrain LOD chunk keeps the previousWorld it was loaded with, the origin.
	 */
	inline bool DrawnWithoutMotion(const RE::BSGeometry& a_geometry)
	{
		const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_geometry.GetGeometryRuntimeData().shaderProperty.get());
		return lighting && (IsLodObject(*lighting, a_geometry) || IsLodLand(*lighting, a_geometry));
	}

	/** @brief The engine's verdict on whether an object casts. Faded reads the material's alpha alone; the fade node's share is FadeStateCS's. */
	ShadowReject ShadowCasterReject(const SceneCapture::LeafView& a_leaf);
	/** @brief The same from the Lighting property's flags, the geometry type and the material. Never NotLighting. */
	ShadowReject ShadowCasterReject(std::uint64_t a_flags, std::uint8_t a_type, bool a_blended, float a_materialAlpha);
	/** @brief Whether a Lighting property's flags give it no shadow pass in any view. DCLF writes the activeLightMask bits its entry still needs. */
	bool CastsNoShadow(const SceneCapture::LeafView& a_leaf);

	/** @brief BSLightingShaderProperty::DetermineUtilityShaderDecl (vtable 0x3D, AE 106515). */
	std::uint32_t UtilityShaderDecl(std::uint64_t a_flags);
	/** @brief The Utility technique the engine derives for a caster, without the view's mode bits. The registered pass is this plus 0x2B. */
	std::uint32_t ShadowUtilityTechnique(const SceneCapture::LeafView& a_leaf);
	/** @brief The same from a Lighting property's flags and whether its geometry alpha tests. */
	std::uint32_t ShadowUtilityTechnique(std::uint64_t a_flags, bool a_alphaTesting);
	/** @brief Every value ShadowUtilityTechnique can return for a caster. */
	std::vector<std::uint32_t> AllShadowUtilityTechniques();

	/** @brief The technique bits of one accumulator render mode, 0xC RenderDepth to 0xF Pb. */
	std::uint32_t ShadowModeBits(std::uint32_t a_renderMode);
	/** @brief The shadow views' render modes: 0xD plain, 0xE clamped, 0xF paraboloid. */
	inline constexpr std::uint32_t kFirstShadowMode = 0xD, kShadowModes = 3;
}
