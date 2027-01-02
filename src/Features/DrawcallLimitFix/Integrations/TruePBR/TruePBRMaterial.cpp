// TruePBR's material contributor, which evaluates PBR passes in SetupMaterial's place.

#include "Features/DrawcallLimitFix/Integrations/TruePBR/TruePBRIntegration.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialPortVanilla.h"

#include <cstddef>
#include <cstring>
#include <utility>

#include "Globals.h"
#include "ShaderCache.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace DCLF::Integrations::TruePBR
{
	namespace
	{
		using PBR = BSLightingShaderMaterialPBR;
		using PBRLandscape = BSLightingShaderMaterialPBRLandscape;
		using Technique = SIE::ShaderCache::LightingShaderTechniques;
		using ShaderFlag = SIE::ShaderCache::LightingShaderFlags;
		using Evaluation = Api::MaterialContributorEvaluation;
		using MaterialPort::kMaxMaterialBytes;
		using MaterialPort::kMaxTextureFields;

		static_assert(sizeof(PBR) <= kMaxMaterialBytes);
		static_assert(sizeof(PBRLandscape) <= kMaxMaterialBytes);
		static_assert(kTextureRegisters.size() == ::TruePBR::NumExtendedTextures && kTextureRegisters.front() == ::TruePBR::FirstExtendedTexture &&
					  kTextureRegisters.back() == ::TruePBR::FirstExtendedTexture + ::TruePBR::NumExtendedTextures - 1);

		constexpr std::uint32_t ShaderFlagBit(ShaderFlag a_flag) { return static_cast<std::uint32_t>(a_flag); }

		constexpr auto kLandscapeFeature = static_cast<std::uint32_t>(RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend);  // PBRLandscape::GetFeature

		constexpr auto kAnisotropic = static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kAnisotropic);
		constexpr auto kBilinear = static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kBilinear);
		constexpr auto kWrap = static_cast<std::uint32_t>(RE::BSGraphics::TextureAddressMode::kWrapSWrapT);
		constexpr auto kClamp = static_cast<std::uint32_t>(RE::BSGraphics::TextureAddressMode::kClampSClampT);

		constexpr std::uint32_t kVSTexcoordOffset = VSVariable("TexcoordOffset");
		constexpr std::uint32_t kCharacterLightSlot = 11;
		constexpr std::uint32_t kNormalStart = 7;  // TruePBR's landscape normals, t7..t12

		constexpr std::uint32_t kTiles = PBRLandscape::NumTiles;
		// Displacement layers are its feature textures from local 0, RMAOS layers from local kTiles.
		static_assert(2 * kTiles == kTextureRegisters.size());

		/**
		 * @brief The snapshot's bytes as the class they were copied from, once its size is tested. Nothing may copy or destroy the object, or
		 * follow a pointer in it: the textures may be gone.
		 */
		template <class Material>
		const Material& As(const Evaluation& a_evaluation)
		{
			static_assert(alignof(Material) <= alignof(MaterialPort::MaterialSnapshot));
			return *reinterpret_cast<const Material*>(a_evaluation.snapshot.bytes.data());
		}

		/** @brief The view of a texture field of As's object. */
		ID3D11ShaderResourceView* ViewOf(const Evaluation& a_evaluation, const RE::NiPointer<RE::NiSourceTexture>& a_field)
		{
			return a_evaluation.View(static_cast<std::uint16_t>(reinterpret_cast<const std::byte*>(&a_field) - a_evaluation.snapshot.bytes.data()));
		}

		/** @brief RendererShadowState's Set* calls, in the record's terms. */
		struct Writer
		{
			Evaluation& out;

			// SetPSConstant<T>: sizeof(T) bytes at the variable's offset, leaving the rest of the float4 untouched.
			void PS(std::uint32_t a_variable, const float* a_values, std::uint32_t a_count)
			{
				std::memcpy(out.PSFloats() + LightingPSLayout().offset[a_variable], a_values, a_count * sizeof(float));
			}
			void PSBits(std::uint32_t a_variable, std::uint32_t a_bits)
			{
				std::memcpy(out.PSFloats() + LightingPSLayout().offset[a_variable], &a_bits, sizeof(a_bits));
			}
			void VS(std::uint32_t a_variable, const float* a_values, std::uint32_t a_count)
			{
				std::memcpy(out.VSFloats() + LightingVSLayout().offset[a_variable], a_values, a_count * sizeof(float));
			}
			// SetPSTexture and SetPSTextureAddressMode, plus SetPSTextureFilterMode.
			void Texture(std::uint32_t a_slot, ID3D11ShaderResourceView* a_view, std::uint32_t a_address) { out.BindTexture(a_slot, a_view, a_address); }
			void Texture(std::uint32_t a_slot, ID3D11ShaderResourceView* a_view, std::uint32_t a_address, std::uint32_t a_filter)
			{
				Texture(a_slot, a_view, a_address);
				out.SetFilterMode(a_slot, a_filter);
			}
			// A slot of the row's own, which vanilla has no register for.
			void FeatureTexture(std::uint32_t a_local, ID3D11ShaderResourceView* a_view) { out.FeatureTexture(a_local, a_view); }
		};

		/** @brief As the shader takes them. */
		std::array<float, 4> GlintValues(const GlintParameters& a_glint)
		{
			return { a_glint.screenSpaceScale, 40.f - a_glint.logMicrofacetDensity, a_glint.microfacetRoughness, a_glint.densityRandomization };
		}

		void Landscape(const Evaluation& a_snapshot, const MaterialPort::VanillaFrame& a_frame, Writer& a_write)
		{
			// Without a default a full-PBR tile samples no RMAOS, giving AO 0 and roughness 0.
			const auto orDefault = [&](const RE::NiPointer<RE::NiSourceTexture>& a_field, ID3D11ShaderResourceView* a_default) {
				return a_field ? ViewOf(a_snapshot, a_field) : a_default;
			};
			const auto& material = As<PBRLandscape>(a_snapshot);
			for (std::uint32_t tile = 0; tile < kTiles; ++tile) {
				a_write.Texture(tile, orDefault(material.landscapeBaseColorTextures[tile], a_frame.defaultBlackView), kWrap, kAnisotropic);
				a_write.Texture(kNormalStart + tile, orDefault(material.landscapeNormalTextures[tile], a_frame.defaultNormalMapView), kWrap, kAnisotropic);
				a_write.FeatureTexture(tile, orDefault(material.landscapeDisplacementTextures[tile], a_frame.defaultBlackView));
				a_write.FeatureTexture(kTiles + tile, orDefault(material.landscapeRMAOSTextures[tile], a_frame.defaultWhiteView));
			}
			if (material.terrainOverlayTexture)
				a_write.Texture(13, ViewOf(a_snapshot, material.terrainOverlayTexture), kClamp, kAnisotropic);
			if (material.terrainNoiseTexture)
				a_write.Texture(15, ViewOf(a_snapshot, material.terrainNoiseTexture), kWrap, kBilinear);

			std::uint32_t flags = 0;
			for (std::uint32_t tile = 0; tile < kTiles; ++tile) {
				if (!material.isPbr[tile])
					continue;
				flags |= 1u << tile;
				const void* displacement = material.landscapeDisplacementTextures[tile].get();
				if (displacement != nullptr && displacement != a_frame.defaultBlack)
					flags |= 1u << (kTiles + tile);
				if (material.glintParameters[tile].enabled)
					flags |= 1u << (2 * kTiles + tile);
			}
			a_write.PSBits(PSVariable("PBRFlags"), flags);

			for (std::uint32_t tile = 0; tile < kTiles; ++tile) {
				const float params[3]{ material.roughnessScales[tile], material.displacementScales[tile], material.specularLevels[tile] };
				a_write.PS(PSVariable("PBRParams1") + tile, params, 3);
				a_write.PS(PSVariable("LandscapeTexture1GlintParameters") + tile, GlintValues(material.glintParameters[tile]).data(), 4);
			}
		}

		// None and TreeAnim, with the textures checked present.
		void Object(const Evaluation& a_snapshot, std::uint32_t a_lightingFlags, const MaterialPort::VanillaFrame& a_frame, Writer& a_write)
		{
			const auto& material = As<PBR>(a_snapshot);
			const auto clampMode = static_cast<std::uint32_t>(material.textureClampMode);
			const auto diffuseTarget = material.diffuseRenderTargetSourceIndex;
			a_write.Texture(0, diffuseTarget != -1 ? MaterialPort::RenderTargetView(a_frame, diffuseTarget) : ViewOf(a_snapshot, material.diffuseTexture), clampMode, kAnisotropic);
			a_write.Texture(1, ViewOf(a_snapshot, material.normalTexture), clampMode, kAnisotropic);
			a_write.Texture(5, ViewOf(a_snapshot, material.rmaosTexture), clampMode, kAnisotropic);

			const auto has = [&](PBRFlags a_flag) { return material.pbrFlags.any(a_flag); };
			std::uint32_t shaderFlags = 0;
			const auto set = [&](PBRShaderFlags a_flag) { shaderFlags |= static_cast<std::uint32_t>(a_flag); };
			const auto color = [&](std::uint32_t a_variable, const RE::NiColor& a_color, float a_fourth) {
				const float values[4]{ a_color.red, a_color.green, a_color.blue, a_fourth };
				a_write.PS(a_variable, values, 4);
			};

			if (!has(PBRFlags::TwoLayer) && !has(PBRFlags::HairMarschner)) {
				if (has(PBRFlags::ThinSurface))
					set(PBRShaderFlags::ThinSurface);
				if (has(PBRFlags::Foliage))
					set(PBRShaderFlags::Foliage);
			}
			const auto& thinSurface = material.GetThinSurfaceParameters();
			const float lightingEffectParams[4]{ material.GetSubsurfaceBalance(), thinSurface[0], thinSurface[1], thinSurface[2] };
			a_write.PS(PSVariable("LightingEffectParams"), lightingEffectParams, 4);

			if (has(PBRFlags::TwoLayer)) {
				set(PBRShaderFlags::TwoLayer);
				if (has(PBRFlags::InterlayerParallax))
					set(PBRShaderFlags::InterlayerParallax);
				if (has(PBRFlags::CoatNormal))
					set(PBRShaderFlags::CoatNormal);
				if (has(PBRFlags::ColoredCoat))
					set(PBRShaderFlags::ColoredCoat);
				color(PSVariable("PBRParams2"), material.GetCoatColor(), material.GetCoatStrength());
				const float params3[4]{ material.GetCoatRoughness(), material.GetCoatSpecularLevel(), 0.f, 0.f };
				a_write.PS(PSVariable("MultiLayerParallaxData"), params3, 4);
			} else if (has(PBRFlags::HairMarschner)) {
				set(PBRShaderFlags::HairMarschner);
			} else {
				if (has(PBRFlags::Subsurface)) {
					set(PBRShaderFlags::Subsurface);
					color(PSVariable("PBRParams2"), material.GetSubsurfaceColor(), material.GetSubsurfaceOpacity());
				}
				if (has(PBRFlags::Fuzz)) {
					set(PBRShaderFlags::Fuzz);
					color(PSVariable("MultiLayerParallaxData"), material.GetFuzzColor(), material.GetFuzzWeight());
				} else {
					if (const auto& glint = material.GetGlintParameters(); glint.enabled) {
						set(PBRShaderFlags::Glint);
						a_write.PS(PSVariable("MultiLayerParallaxData"), GlintValues(glint).data(), 4);
					}
					if ((a_lightingFlags & ShaderFlagBit(ShaderFlag::ProjectedUV)) != 0) {
						if (const auto& glint = material.GetProjectedMaterialGlintParameters(); glint.enabled) {
							set(PBRShaderFlags::ProjectedGlint);
							a_write.PS(PSVariable("SparkleParams"), GlintValues(glint).data(), 4);
						}
					}
				}
			}

			const auto& projectedScale = material.GetProjectedMaterialBaseColorScale();
			const float projected1[4]{ projectedScale[0], projectedScale[1], projectedScale[2], material.GetFuzzRoughness() };
			a_write.PS(PSVariable("MaterialObjectRGBScale"), projected1, 4);
			const float projected2[4]{ material.GetProjectedMaterialRoughness(), material.GetProjectedMaterialSpecularLevel(), 0.f, 0.f };
			a_write.PS(PSVariable("ParallaxOccData"), projected2, 4);

			// Optional maps are bound only when present and not the default they stand for.
			const auto optionalMap = [&](const RE::NiPointer<RE::NiSourceTexture>& a_field, const void* a_default, std::uint32_t a_slot, PBRShaderFlags a_flag) {
				if (!a_field || a_field.get() == a_default)
					return;
				a_write.Texture(a_slot, ViewOf(a_snapshot, a_field), clampMode, kAnisotropic);
				set(a_flag);
			};
			optionalMap(material.emissiveTexture, a_frame.defaultBlack, 6, PBRShaderFlags::HasEmissive);
			optionalMap(material.displacementTexture, a_frame.defaultBlack, 4, PBRShaderFlags::HasDisplacement);
			optionalMap(material.featuresTexture0, a_frame.defaultWhite, 12, PBRShaderFlags::HasFeaturesTexture0);
			optionalMap(material.featuresTexture1, a_frame.defaultWhite, 9, PBRShaderFlags::HasFeaturesTexture1);
			// TruePBR's HasFuzzRoughnessTexture: the displacement map's green, when asked for and the map is loaded.
			if ((shaderFlags & static_cast<std::uint32_t>(PBRShaderFlags::HasDisplacement)) != 0 && (shaderFlags & static_cast<std::uint32_t>(PBRShaderFlags::Fuzz)) != 0 &&
				material.fuzzRoughnessTexture && ViewOf(a_snapshot, material.displacementTexture) != nullptr)
				set(PBRShaderFlags::HasFuzzRoughnessTexture);

			a_write.PSBits(PSVariable("PBRFlags"), shaderFlags);

			const float params1[3]{ material.GetRoughnessScale(), material.GetDisplacementScale(), material.GetSpecularLevel() };
			a_write.PS(PSVariable("PBRParams1"), params1, 3);
		}
	}

	bool OwnClass(const void* a_vtable)
	{
		static const auto [begin, end] = [] {
			const auto base = reinterpret_cast<std::uintptr_t>(&__ImageBase);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + __ImageBase.e_lfanew);
			return std::pair{ base, base + nt->OptionalHeader.SizeOfImage };
		}();
		const auto address = reinterpret_cast<std::uintptr_t>(a_vtable);
		return address >= begin && address < end;
	}

	void SampleFrame(Api::MaterialContributorFrame& a_frame)
	{
		a_frame.SetActive(globals::features::truePBR.loaded);
	}

	bool PBRTakesPass(const Evaluation& a_evaluation)
	{
		const std::uint32_t held = MaterialPort::TechniqueDescriptor(a_evaluation.Pass(), a_evaluation.vanilla);
		const auto technique = SIE::ShaderCache::GetLightingTechnique(held);
		return technique != Technique::LODLand && technique != Technique::LODLandNoise && (held & ShaderFlagBit(ShaderFlag::TruePbr)) != 0;
	}

	Api::MaterialOutcome EvaluatePBR(Evaluation& a_evaluation)
	{
		// Only called for a pass PBRTakesPass took, while TruePBR is loaded.
		const auto& frame = a_evaluation.vanilla;
		const std::uint32_t held = MaterialPort::TechniqueDescriptor(a_evaluation.Pass(), frame);
		const std::uint32_t lightingFlags = held & 0xffffffu;
		const auto technique = SIE::ShaderCache::GetLightingTechnique(held);

		const bool landscape = technique == Technique::MTLand || technique == Technique::MTLandLODBlend;
		const bool object = technique == Technique::None || technique == Technique::TreeAnim;
		// The technique says which class the material must be.
		if (landscape && (a_evaluation.Feature() != kLandscapeFeature || a_evaluation.Size() < sizeof(PBRLandscape)))
			return Api::MaterialOutcome::Uncovered;
		if (object) {
			if (!a_evaluation.OwnClass() || a_evaluation.Size() < sizeof(PBR))
				return Api::MaterialOutcome::Uncovered;
			// A missing diffuse, normal or RMAOS returns to vanilla, with nothing written before it.
			if (const auto& material = As<PBR>(a_evaluation); !material.diffuseTexture || !material.normalTexture || !material.rmaosTexture)
				return Api::MaterialOutcome::HandBack;
		}
		if (a_evaluation.Size() < sizeof(RE::BSLightingShaderMaterialBase))
			return Api::MaterialOutcome::Uncovered;

		a_evaluation.ResetRecord();
		Writer write{ a_evaluation };
		if (landscape)
			Landscape(a_evaluation, frame, write);
		else if (object)
			Object(a_evaluation, lightingFlags, frame, write);

		// TexcoordOffset: the buffer index unmasked.
		const auto& base = As<RE::BSShaderMaterial>(a_evaluation);
		const auto& offset = base.texCoordOffset[frame.textureTransformBuffer];
		const auto& scale = base.texCoordScale[frame.textureTransformBuffer];
		const float texcoord[4]{ offset.x, offset.y, scale.x, scale.y };
		write.VS(kVSTexcoordOffset, texcoord, 4);

		if (lightingFlags & ShaderFlagBit(ShaderFlag::CharacterLight)) {
			// t11 is the adapted luminance, which the draws read from the frame's register, so the record has no view. Its filter mode is
			// left alone. The params are zero while disabled.
			write.Texture(kCharacterLightSlot, nullptr, kClamp);
			std::array<float, 4> params{};
			if (frame.fullBright)
				params = frame.characterLight;
			write.PS(PSVariable("CharacterLightParams"), params.data(), 4);
		}
		return Api::MaterialOutcome::Made;
	}

	void PBRTextureFields(const RE::BSShaderMaterial& a_material, std::uint16_t* a_out, std::uint32_t& a_count)
	{
		a_count = 0;
		const auto add = [&](std::size_t a_offset) {
			if (a_count < kMaxTextureFields)
				a_out[a_count++] = static_cast<std::uint16_t>(a_offset);
		};
		if (static_cast<std::uint32_t>(a_material.GetFeature()) == kLandscapeFeature) {
			for (std::uint32_t tile = 0; tile < kTiles; ++tile)
				for (const auto base : { offsetof(PBRLandscape, landscapeBaseColorTextures), offsetof(PBRLandscape, landscapeNormalTextures),
						 offsetof(PBRLandscape, landscapeDisplacementTextures), offsetof(PBRLandscape, landscapeRMAOSTextures) })
					add(base + tile * sizeof(void*));
			add(offsetof(PBRLandscape, terrainOverlayTexture));
			add(offsetof(PBRLandscape, terrainNoiseTexture));
			return;
		}
		for (const auto field : { offsetof(PBR, diffuseTexture), offsetof(PBR, normalTexture), offsetof(PBR, rimSoftLightingTexture),
				 offsetof(PBR, specularBackLightingTexture), offsetof(PBR, rmaosTexture), offsetof(PBR, emissiveTexture), offsetof(PBR, displacementTexture),
				 offsetof(PBR, featuresTexture0), offsetof(PBR, featuresTexture1) })
			add(field);
	}

	std::uint32_t PBRMaterialBytes(const RE::BSShaderMaterial& a_material)
	{
		return static_cast<std::uint32_t>(a_material.GetFeature()) == kLandscapeFeature ? static_cast<std::uint32_t>(sizeof(PBRLandscape)) :
		                                                                                  static_cast<std::uint32_t>(sizeof(PBR));
	}

	static_assert(4 * PBRLandscape::NumTiles + 2 <= kMaxTextureFields);
}
