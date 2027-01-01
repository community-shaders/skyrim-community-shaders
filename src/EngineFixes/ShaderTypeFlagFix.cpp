#include "ShaderTypeFlagFix.h"

#include "Features/DrawcallLimitFix.h"

#include <mutex>
#include <unordered_set>

namespace
{
	using MaterialFeature = RE::BSShaderMaterial::Feature;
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

	/** @brief Nothing for a type whose flags are left alone. */
	std::optional<Layout> MaterialLayout(MaterialFeature a_feature)
	{
		switch (a_feature) {
		case MaterialFeature::kEnvironmentMap:
			return Layout{ sizeof(RE::BSLightingShaderMaterialEnvmap), kA0 | kA8 };
		case MaterialFeature::kGlowMap:
		case MaterialFeature::kParallax:
			static_assert(sizeof(RE::BSLightingShaderMaterialGlowmap) == sizeof(RE::BSLightingShaderMaterialParallax));
			return Layout{ sizeof(RE::BSLightingShaderMaterialGlowmap), kA0 };
		case MaterialFeature::kFaceGen:
			return Layout{ sizeof(RE::BSLightingShaderMaterialFacegen), kA0 | kA8 | kB0 };
		case MaterialFeature::kFaceGenRGBTint:
		case MaterialFeature::kHairTint:
		case MaterialFeature::kMultiIndexTriShapeSnow:
			static_assert(sizeof(RE::BSLightingShaderMaterialFacegenTint) == sizeof(RE::BSLightingShaderMaterialHairTint) && sizeof(RE::BSLightingShaderMaterialFacegenTint) == sizeof(RE::BSLightingShaderMaterialSnow));
			return Layout{ sizeof(RE::BSLightingShaderMaterialFacegenTint), 0 };
		case MaterialFeature::kParallaxOcc:
			return Layout{ sizeof(RE::BSLightingShaderMaterialParallaxOcc), kA0 };
		case MaterialFeature::kMultilayerParallax:
			return Layout{ sizeof(RE::BSLightingShaderMaterialMultiLayerParallax), kA0 | kA8 | kB0 };
		case MaterialFeature::kEye:
			return Layout{ sizeof(RE::BSLightingShaderMaterialEye), kA0 | kA8 };
		case MaterialFeature::kMultiTexLand:
		case MaterialFeature::kMultiTexLandLODBlend:
		case MaterialFeature::kLODLand:
		case MaterialFeature::kLODLandNoise:
			return std::nullopt;
		default:  // the other types use the base class
			return Layout{ sizeof(RE::BSLightingShaderMaterialBase), 0 };
		}
	}

	/**
	 * @brief The flag that selects a technique and what BSLightingShader::SetupMaterial reads for it behind the base class.
	 *
	 * Landscape techniques are the game's own to set. The snow sparkle also reads past a Default material, but only numbers:
	 * the game's glaciers are made that way, and without the flags they would lose their snow.
	 */
	struct Technique
	{
		MaterialFeature feature;
		Flag flag;
		Layout reads;
	};
	constexpr Technique kTechniques[]{
		{ MaterialFeature::kEnvironmentMap, Flag::kEnvMap, { 0xb4, kA0 | kA8 } },
		{ MaterialFeature::kGlowMap, Flag::kGlowMap, { 0xa8, kA0 } },
		{ MaterialFeature::kParallax, Flag::kParallax, { 0xa8, kA0 } },
		{ MaterialFeature::kFaceGen, Flag::kFace, { 0xb8, kA0 | kA8 | kB0 } },
		{ MaterialFeature::kFaceGenRGBTint, Flag::kFaceGenRGBTint, { 0xac, 0 } },
		{ MaterialFeature::kHairTint, Flag::kHairTint, { 0xac, 0 } },
		{ MaterialFeature::kParallaxOcc, Flag::kParallaxOcclusion, { 0xb0, kA0 } },
		{ MaterialFeature::kMultilayerParallax, Flag::kMultiLayerParallax, { 0xcc, kA0 | kA8 | kB0 } },
		{ MaterialFeature::kEye, Flag::kEyeReflect, { 0xcc, kA0 | kA8 } },
	};

	/** @brief Logs a mesh once, however often it is loaded. */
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

EngineFix::Result ShaderTypeFlagFix::Install()
{
	stl::write_vfunc<0x19, BSLightingShaderProperty_LinkObject>(RE::VTABLE_BSLightingShaderProperty[0]);
	return Result::Applied;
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
	while (true) {
		const auto selected = static_cast<MaterialFeature>(DrawcallLimitFix::SelectLightingTechnique(a_property->flags.underlying()));
		const auto* technique = std::ranges::find(kTechniques, selected, &Technique::feature);
		if (technique == std::end(kTechniques) || layout->Holds(technique->reads))
			break;
		a_property->flags.reset(technique->flag);
		Report(*a_property, a_stream, technique->flag);
	}
}
