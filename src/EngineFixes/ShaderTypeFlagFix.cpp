#include "ShaderTypeFlagFix.h"

#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"

#include <mutex>
#include <unordered_set>

namespace
{
	using Feature = RE::BSShaderMaterial::Feature;
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;

	// Texture pointers behind BSLightingShaderMaterialBase's members, by offset.
	constexpr std::uint32_t kA0 = 1 << 0;
	constexpr std::uint32_t kA8 = 1 << 1;
	constexpr std::uint32_t kB0 = 1 << 2;

	struct Layout
	{
		std::uint32_t bytes = 0;
		std::uint32_t textures = 0;

		bool Holds(const Layout& a_read) const { return bytes >= a_read.bytes && (a_read.textures & ~textures) == 0; }
	};

	/** @brief What a shader type's material class holds, or nothing for a type whose flags are left alone. */
	std::optional<Layout> MaterialLayout(Feature a_feature)
	{
		switch (a_feature) {
		case Feature::kEnvironmentMap:
			return Layout{ 0xb8, kA0 | kA8 };
		case Feature::kGlowMap:
		case Feature::kParallax:
			return Layout{ 0xa8, kA0 };
		case Feature::kFaceGen:
			return Layout{ 0xb8, kA0 | kA8 | kB0 };
		case Feature::kFaceGenRGBTint:
		case Feature::kHairTint:
		case Feature::kMultiIndexTriShapeSnow:
			return Layout{ 0xb0, 0 };
		case Feature::kParallaxOcc:
			return Layout{ 0xb0, kA0 };
		case Feature::kMultilayerParallax:
			return Layout{ 0xd0, kA0 | kA8 | kB0 };
		case Feature::kEye:
			return Layout{ 0xd0, kA0 | kA8 };
		case Feature::kMultiTexLand:
		case Feature::kMultiTexLandLODBlend:
		case Feature::kLODLand:
		case Feature::kLODLandNoise:
			return std::nullopt;
		default:  // the other types use the base class
			return Layout{ 0xa0, 0 };
		}
	}

	struct Technique
	{
		Flag flag;
		Layout reads;
	};

	/**
	 * @brief The flag that selects a technique and what BSLightingShader::SetupMaterial reads for it behind the base class.
	 *
	 * Landscape techniques are the game's own to set. The snow sparkle also reads past a Default material, but only numbers:
	 * the game's glaciers are made that way, and without the flags they would lose their snow.
	 */
	std::optional<Technique> TechniqueOf(std::uint32_t a_technique)
	{
		switch (static_cast<Feature>(a_technique)) {
		case Feature::kEnvironmentMap:
			return Technique{ Flag::kEnvMap, { 0xb4, kA0 | kA8 } };
		case Feature::kGlowMap:
			return Technique{ Flag::kGlowMap, { 0xa8, kA0 } };
		case Feature::kParallax:
			return Technique{ Flag::kParallax, { 0xa8, kA0 } };
		case Feature::kFaceGen:
			return Technique{ Flag::kFace, { 0xb8, kA0 | kA8 | kB0 } };
		case Feature::kFaceGenRGBTint:
			return Technique{ Flag::kFaceGenRGBTint, { 0xac, 0 } };
		case Feature::kHairTint:
			return Technique{ Flag::kHairTint, { 0xac, 0 } };
		case Feature::kParallaxOcc:
			return Technique{ Flag::kParallaxOcclusion, { 0xb0, kA0 } };
		case Feature::kMultilayerParallax:
			return Technique{ Flag::kMultiLayerParallax, { 0xcc, kA0 | kA8 | kB0 } };
		case Feature::kEye:
			return Technique{ Flag::kEyeReflect, { 0xcc, kA0 | kA8 } };
		default:
			return std::nullopt;
		}
	}

	/** @brief Names the mesh in the log, once however often it is loaded. */
	void Report(const RE::BSLightingShaderProperty& a_property, const RE::NiStream& a_stream, Flag a_flag)
	{
		const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property.material);
		const char* diffuse = material->textureSet ? material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		auto text = std::format("{} (diffuse {}): shader type {} does not hold what shader flag bit {} asks for, flag cleared", a_stream.inputFilePath,
			diffuse ? diffuse : "none", static_cast<int>(a_property.material->GetFeature()), std::countr_zero(static_cast<std::uint64_t>(a_flag)));

		static std::mutex mutex;
		static std::unordered_set<std::string> reported;
		const std::scoped_lock lock(mutex);
		if (const auto [it, added] = reported.insert(std::move(text)); added)
			logger::warn("[Shader Type Flag Fix] {}", *it);
	}
}

void ShaderTypeFlagFix::Install()
{
	stl::write_vfunc<0x19, BSLightingShaderProperty_LinkObject>(RE::VTABLE_BSLightingShaderProperty[0]);
}

void ShaderTypeFlagFix::BSLightingShaderProperty_LinkObject::thunk(RE::BSLightingShaderProperty* a_property, RE::NiStream& a_stream)
{
	func(a_property, a_stream);

	// TruePBR marks its materials with kVertexLighting and draws them with its own technique and textures.
	if (!a_property->material || a_property->flags.any(Flag::kVertexLighting))
		return;

	const auto layout = MaterialLayout(a_property->material->GetFeature());
	if (!layout)
		return;

	// Clearing one flag can uncover the next technique in the engine's order.
	while (const auto technique = TechniqueOf(DCLF::SelectLightingTechnique(a_property->flags.underlying()))) {
		if (layout->Holds(technique->reads))
			break;
		a_property->flags.reset(technique->flag);
		Report(*a_property, a_stream, technique->flag);
	}
}
