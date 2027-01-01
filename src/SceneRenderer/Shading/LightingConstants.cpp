#include "SceneRenderer/Shading/LightingConstants.h"
#include "Features/DrawcallLimitFix/Integrations/LinearLighting/LinearLighting.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/GeometryPort.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "ShaderCache.h"
#include "Snapshot/EngineReads.h"

namespace SceneRenderer
{
	namespace
	{
		// BSShaderManager::State (AE 390951, SE 513211), and AE's 0.2.
		constexpr Engine::Offset kStateTimer{ { 390953 }, { 513213 } };            // State+0x20: timerValues[0]
		constexpr Engine::Offset kStateLandFadeSeconds{ { 390972 }, { 513232 } };  // State+0x98: landLOFadeSeconds
		constexpr Engine::Offset kStateOldGridCenterX{ { 390976 }, { 513236 } };   // State+0xa8: oldGridArrayCenter
		constexpr Engine::Offset kStateOldGridCenterY{ { 390977 }, { 513237 } };
		constexpr Engine::Offset kLodLandBlend{ { 390936 }, { 513195 } };      // byte: SetupMaterial's LODTexParams.z
		constexpr Engine::Offset kStateGridCenterX{ { 390978 }, { 513238 } };  // State+0xb0: gridArrayCenter
		constexpr Engine::Offset kStateGridCenterY{ { 390979 }, { 513238, 0x4 } };
		constexpr Engine::Offset kStateGridLerpStart{ { 390980 }, { 513239 } };  // State+0xb8: gridArrayLerpStart
		constexpr Engine::Offset kLandFadeFraction{ { 470010 }, {} };            // AE only. SE's code divides by 5

		// In dwords, or ~0 when the permutation or a_variables lacks it. The places are 0 for undeclared variables too, so 0 only counts for the
		// group's first.
		std::uint32_t OffsetOf(std::span<const std::uint8_t> a_table, std::uint64_t a_variables, std::uint32_t a_variable, std::uint32_t a_firstVariable)
		{
			if (!((a_variables >> a_variable) & 1) || a_variable >= a_table.size())
				return ~0u;
			const std::uint32_t offset = a_table[a_variable];
			return (offset == 0 && a_variable != a_firstVariable) ? ~0u : offset;
		}
	}

	std::span<const std::uint8_t> LightingVSPlaces()
	{
		static constexpr std::array<std::uint8_t, 17> places{ 0, 12, 24, 28, 32, 36, 40, 52, 56, 0, 4, 8, 0, 4, 8, 12, 0 };
		return places;
	}

	std::span<const std::uint8_t> LightingPSPlaces(std::uint32_t a_pixelDescriptor)
	{
		using Places = std::array<std::uint8_t, 51>;
		static constexpr Places kAll{
			116, 60, 88, 0, 4, 44, 56, 12, 17, 16, 8,  // PerGeometry, to ShadowLightMaskSelect
			8,                                         // VPOSOffset
			24, 36, 40, 0, 28, 32, 0,                  // PerGeometry, from ProjectedUVParams
			0, 4,                                      // FogColor, ColourOutputClamp
			8, 12, 4, 0, 16, 20, 24, 28, 32,           // PerMaterial, to IBLParams
			36, 40, 44, 48, 52,                        // snow
			56, 60, 61,                                // CharacterLightParams, PBRFlags, PBRParams1
			36, 40, 44, 48, 52,                        // LandscapeTexture2..6PBRParams
			64, 4, 8, 12, 16, 20, 24,                  // PBRParams2, the landscape's glints
			68                                         // MaterialObjectRGBScale
		};
		static constexpr auto without = [](std::initializer_list<std::pair<std::uint32_t, std::uint32_t>> a_ranges) {
			Places places = kAll;
			for (const auto& [first, last] : a_ranges)
				for (std::uint32_t i = first; i <= last; ++i)
					places[i] = 0;
			return places;
		};
		static constexpr Places kVanilla = without({ { 38, 42 }, { 44, 49 } });
		static constexpr Places kPbr = without({ { 30, 34 }, { 38, 42 }, { 44, 49 } });
		static constexpr Places kPbrLandscape = without({ { 21, 23 }, { 25, 27 }, { 30, 34 } });

		using Technique = SIE::ShaderCache::LightingShaderTechniques;
		if (!(a_pixelDescriptor & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr)))
			return kVanilla;
		const auto technique = static_cast<Technique>((a_pixelDescriptor >> 24) & 0x3f);
		return technique == Technique::MTLand || technique == Technique::MTLandLODBlend ? kPbrLandscape : kPbr;
	}

	std::span<const std::uint8_t> ConstantPlaces(const PipelineKey& a_key, bool a_pixel)
	{
		if (const std::uint8_t kind = Extensions::FamilyRules(a_key.rasterFlags).kind)
			return MaterialPlaces(kind, a_key.passDescriptor, a_pixel);
		return a_pixel ? LightingPSPlaces(a_key.pixelDescriptor) : LightingVSPlaces();
	}

	std::span<const std::uint8_t> MaterialPlaces(std::uint8_t a_kind, std::uint32_t a_pass, bool a_pixel)
	{
		if (a_kind) {
			const auto& space = Extensions::MaterialSpaceOf(a_kind);
			return a_pixel ? space.ps.places : space.vs.places;
		}
		// The places depend on TruePbr and the landscape techniques, which the pixel descriptor takes from the pass unless the split drops them.
		return a_pixel ? LightingPSPlaces(a_pass & ~Extensions::LightingPixelDropped()) : LightingVSPlaces();
	}

	void WriteFrameFog(const TechniqueInputs& a_inputs, FrameFog& a_out)
	{
		if (a_inputs.fogFar != 0.0f || a_inputs.fogNear != 0.0f) {
			const float inverseRange = 1.0f / (a_inputs.fogFar - a_inputs.fogNear);
			a_out[0] = inverseRange * a_inputs.fogNear;
			a_out[1] = inverseRange;
			a_out[2] = a_inputs.fogPower;
			a_out[3] = a_inputs.fogClamp;
		} else {
			a_out[0] = 5000000.0f;
			a_out[1] = 0.1f;
			a_out[2] = 1.0f;
			a_out[3] = 0.0f;
		}
		std::ranges::copy(a_inputs.fogNearColor, &a_out[4]);
		a_out[7] = a_inputs.invFrameBufferRange;
		std::ranges::copy(a_inputs.fogFarColor, &a_out[8]);
	}

	void CaptureExtrasInputs(std::array<float, 3>& a_landBlend, std::array<float, 4>& a_projectedGlobals)
	{
		CS_ENGINE_READ_MARK(ShaderManagerState);
		auto at = [](std::uintptr_t a_offset) { return *reinterpret_cast<const float*>(REL::Offset(a_offset).address()); };
		// SetupGeometry for techniques 8 and 19 blends two positions by its clock. Each runtime's own arithmetic, to match bits: AE multiplies by 0.2
		// (AE 470010) over the fade seconds, SE (SE 100583) divides by fade seconds times 5.
		const float elapsed = at(kStateTimer) - at(kStateGridLerpStart);
		float t = REL::Module::IsSE() ? elapsed / (at(kStateLandFadeSeconds) * 5.0f) : elapsed * (at(kLandFadeFraction) / at(kStateLandFadeSeconds));
		t = t <= 0.0f ? 0.0f : 1.0f <= t ? 1.0f :
		                                   t;
		a_landBlend[0] = (at(kStateGridCenterX) - at(kStateOldGridCenterX)) * t + at(kStateOldGridCenterX);
		a_landBlend[1] = (at(kStateGridCenterY) - at(kStateOldGridCenterY)) * t + at(kStateOldGridCenterY);
		a_landBlend[2] = *reinterpret_cast<const std::uint8_t*>(REL::Offset(kLodLandBlend).address()) ? 1.0f : 0.0f;
		// From AE 107327: the two tilings and the projected-normals switch.
		a_projectedGlobals[0] = at(Engine::Address::kProjectedTiling);
		a_projectedGlobals[1] = at(Engine::Address::kProjectedTiling2);
		a_projectedGlobals[2] = 0.0f;
		a_projectedGlobals[3] = *reinterpret_cast<const std::uint8_t*>(REL::Offset(Engine::Address::kProjectedNormals).address()) ? 1.0f : 0.0f;
	}

	ExtrasFrame SampleExtrasFrame()
	{
		ExtrasFrame frame;
		const auto& globals = FrameGlobals::Current();
		std::ranges::copy(globals.landBlend, frame.landBlend);
		std::memcpy(frame.projectedGlobals, globals.projectedGlobals.data(), sizeof(frame.projectedGlobals));
		return frame;
	}

	LightingFrameVertex SampleLightingFrameVertex(const std::array<float, 4>& a_highDetailRange)
	{
		LightingFrameVertex frame;
		std::ranges::copy(a_highDetailRange, frame.highDetailRange);
		return frame;
	}

	LightingFramePixel SampleLightingFramePixel(const FrameFog& a_fog)
	{
		LightingFramePixel frame;
		const auto& globals = FrameGlobals::Current();
		std::copy_n(globals.pipeline->ssrParams, 2, frame.ssrParams);
		if (globals.technique.shadowMaskSized)
			std::ranges::copy(globals.technique.shadowMaskInverseSize, frame.shadowMaskOffset);
		std::ranges::copy(globals.pipeline->worldMapPS, frame.worldMapOverlay);
		std::copy_n(&a_fog[4], 4, frame.fogColor);
		return frame;
	}

	float WriteProjectedRows(const SceneCapture::LeafView& a_leaf, const SceneCapture::PropertyRecord& a_property, std::uint32_t a_technique, std::span<float, kExtraRows * 4> a_rows)
	{
		const bool multiIndex = MultiIndexGeometryType(a_leaf.Type());
		const auto& m = a_leaf.geometry->multiParams;
		// A multi-index shape's passes take the shape's own projection.
		if (multiIndex) {
			float* proj = a_rows.data() + kExtraRowTextureProj * 4;
			for (std::uint32_t r = 0; r < 3; ++r)
				for (std::uint32_t c = 0; c < 4; ++c)
					proj[r * 4 + c] = m[c * 4 + r];  // materialProjection.m[column][row], as stored
		}
		const std::array<float, 4> params = multiIndex ? std::array<float, 4>{ m[16], m[17], m[18], m[19] } :
		                                                 std::array<float, 4>{ a_property.projected[0], a_property.projected[1], a_property.projected[2], a_property.projected[3] };
		float* out = a_rows.data() + kExtraRowProjectedParams * 4;
		const float fade = 1.0f - params[3];
		out[0] = fade * params[0];
		out[1] = 0.0f;  // never written by the engine
		out[2] = params[2];
		out[3] = fade * params[1] + params[3];
		if (multiIndex) {
			out[4] = m[21];  // normalDampener
			out[5] = m[20];  // materialScale
		} else {
			out[4] = a_property.projected[4];  // projectedUVColor
			out[5] = a_property.projected[5];
			out[6] = a_property.projected[6];
		}
		return multiIndex ? kTextureProjShape : a_technique == 1 ? kTextureProjProjection :
		                                                           kTextureProjWorld;
	}

	void BuildObjectRecord(const SceneTables& a_tables, std::uint32_t a_objectIndex, BindlessObject& a_out)
	{
		const auto& object = a_tables.objects[a_objectIndex];
		a_out.ancestorValue = a_tables.ancestorValue[a_objectIndex].value;
		// Its fade root reference in bits 9-31 comes from the root states' family, ORed in below.
		a_out.recordFlags = RecordFlagsOf(object.flags, kNoFadeRoot);
		const auto* key = object.pipelineIndex < a_tables.pipelines.size() ? &a_tables.pipelines[object.pipelineIndex] : nullptr;
		// The native AlphaTestRefBuffer value. 0 when not alpha tested, since the test is then compiled out.
		a_out.alphaTestRef = AlphaTestRefOf(object.flags, key);
		std::fill(std::begin(a_out.featureBlock), std::end(a_out.featureBlock), 0u);
		// Such as TreeWind's tree slot and generation, which is never 0.
		for (const auto& family : a_tables.families.All())
			family.WriteRecordWords(reinterpret_cast<std::uint32_t*>(&a_out), a_objectIndex);
		const bool skinned = (object.flags & kObjectPaletteBlock) && a_objectIndex < a_tables.boneOffset.size();
		const auto palette = skinned ? PaletteRowsOf(a_tables.boneOffset[a_objectIndex], a_tables.boneRows[a_objectIndex]) : PaletteRows{};
		a_out.boneOffset = palette.current;
		a_out.previousBoneOffset = palette.previous;
		a_out.boneRows = skinned ? a_tables.boneRows[a_objectIndex] : 0u;
		const bool extras = a_objectIndex < a_tables.extraOffset.size() && a_tables.extraOffset[a_objectIndex] != kNoExtraRows;
		a_out.extraOffset = extras ? a_tables.extraOffset[a_objectIndex] : 0u;
		a_out.lodFades = 0u;
		if (key && !(object.flags & kObjectNoBindings)) {
			// The draw applies these while the object's fade node has them apply.
			a_out.lodFades = ((key->passDescriptor & 0x200u) ? kLodFadeSpecular | kLodFadeSsr : 0u) | (LightingTechniqueOf(key->passDescriptor) == 1 ? kLodFadeEnvmap : 0u);
			a_out.recordFlags |= RefractionRecordFlagsOf(*key) | FamilyRecordFlagsOf(*key, object.flags) | DecalRecordFlagsOf(*key);
			// The feature bits share the refraction variants' bits. Only Lighting keys' objects have them.
			if (!(key->rasterFlags & kRasterRefraction))
				a_out.recordFlags |= Extensions::FeatureRecordFlagsOf(a_tables.featureBits[a_objectIndex]);
		}
	}

	namespace
	{
		void ReadEmissive(const RE::NiColor* a_colour, LightingShadingInputs& a_in)
		{
			if (!a_colour)
				return;
			a_in.hasEmissive = true;
			a_in.emissiveKey = a_colour;
			a_in.emissive[0] = a_colour->red;
			a_in.emissive[1] = a_colour->green;
			a_in.emissive[2] = a_colour->blue;
		}

		void ReadEffectInputs(const RE::BSEffectShaderProperty& a_property, LightingShadingInputs& a_in)
		{
			const MaterialPort::ScopedMaterial held(a_property);
			if (const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(held.Get())) {  // lifetime-ok: held
				a_in.hasMaterial = true;
				a_in.materialAlpha = material->baseColor.alpha;
				if (const std::uint8_t port = Extensions::PortOfRtti(a_property.GetRTTI()))
					if (const auto colourOf = Extensions::MaterialPorts()[port].colourOf)
						colourOf(a_property, *material, a_in.portColour);
			}
			// AE 105659 re-points emittanceColor as it does a Lighting property's emissiveColor.
			ReadEmissive(a_property.emittanceColor, a_in);
		}

		void ReadLightingInputs(const RE::BSLightingShaderProperty& a_property, LightingShadingInputs& a_in)
		{
			auto& in = a_in;
			// GetRenderPasses computes the LOD fades from the fade node. Without one the property holds whatever an earlier node left, so the object gets
			// full fades, as a new property has.
			const bool fadeNode = a_property.fadeNode != nullptr;  // lifetime-ok: a null test
			in.envmapLODFade = fadeNode ? a_property.envmapLODFade : 1.0f;
			in.specularLODFade = fadeNode ? a_property.specularLODFade : 1.0f;
			in.emissiveMult = a_property.emissiveMult;
			const MaterialPort::ScopedMaterial held(a_property);
			if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(held.Get())) {  // lifetime-ok: held
				in.hasMaterial = true;
				in.materialAlpha = material->materialAlpha;
				in.refractionPower = material->refractionPower;
			}
			ReadEmissive(a_property.emissiveColor, in);
		}
	}

	LightingShadingInputs ReadShadingInputs(const RE::BSShaderProperty& a_property)
	{
		LightingShadingInputs in;
		in.read = true;
		in.flags = a_property.flags.underlying();
		in.alpha = a_property.alpha;
		if (const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property))
			ReadLightingInputs(*lighting, in);
		else if (const auto* effect = netimmerse_cast<const RE::BSEffectShaderProperty*>(&a_property))
			ReadEffectInputs(*effect, in);
		return in;
	}

	namespace
	{
		EmissiveUnits UnitsIn(const DCLF::Integrations::LinearLighting::WorkingSpace* a_space)
		{
			return { a_space, a_space ? globals::features::linearLighting.settings.emitColorMult : 1.0f };
		}
	}

	EmissiveUnits EmissiveUnitsOf(const Extensions::MaterialContributorSamples& a_samples)
	{
		return UnitsIn(DCLF::Integrations::LinearLighting::FrameWorkingSpace(a_samples));
	}

	void SampleShading(const RE::BSGeometry* a_geometry, const RE::BSShaderProperty& a_base, std::uint32_t a_pass, bool a_member, BindlessShading& a_out,
		bool a_engineUnits)
	{
		const EmissiveUnits units = a_engineUnits ? EmissiveUnits{} : UnitsIn(DCLF::Integrations::LinearLighting::LiveWorkingSpace());
		if (const std::uint8_t port = Extensions::PortOfRtti(a_base.GetRTTI())) {
			Extensions::SamplePortShading(port, a_base, a_pass, a_member, a_out, units);
			return;
		}
		const auto& property = static_cast<const RE::BSLightingShaderProperty&>(a_base);
		SampleShadingFrom(ReadShadingInputs(property), a_geometry ? Engine::Lifetime::FadeNodeOf(*a_geometry, &property) : nullptr, a_pass, a_member, a_out, units);
	}

	void SampleShadingFrom(const LightingShadingInputs& a_inputs, const RE::BSFadeNode* a_fadeNode,
		std::uint32_t a_pass, bool a_member, BindlessShading& a_out, const EmissiveUnits& a_units)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		// Which components SetupGeometry writes depends on the pass.
		const bool specular = (a_pass & 0x200u) != 0;
		// MaterialData.x is envmapLODFade at property +0x104, written for Envmap, MultilayerParallax and Eye (AE 107300).
		const std::uint32_t technique = (a_pass >> 24) & 0x3f;
		const bool envmap = technique == 1 || technique == 0xb || technique == 0x10;
		auto& shading = a_out.shading;
		// Refraction has no Lighting pass, but its draw reads MaterialData.x, the refraction LOD fade GetRenderPasses leaves at +0x104, and
		// MaterialData.w, the material's refractionPower.
		const bool refraction = (a_inputs.flags & (static_cast<std::uint64_t>(Flag::kRefraction) | static_cast<std::uint64_t>(Flag::kTempRefraction))) != 0;
		shading.materialData[0] = (envmap || refraction) ? a_inputs.envmapLODFade : 0.0f;
		shading.materialData[1] = specular ? a_inputs.specularLODFade : 0.0f;
		// GetRenderPasses leaves materialAlpha times the fade node's currentFade, for whichever camera called it last. A member uses the material's
		// alone, because the draw multiplies its root's fade in.
		shading.materialData[2] = a_member && a_inputs.hasMaterial ? a_inputs.materialAlpha : a_inputs.alpha;
		shading.materialData[3] = refraction && a_inputs.hasMaterial ? a_inputs.refractionPower : 0.0f;
		const bool hasEmissive = a_inputs.hasEmissive;
		a_out.written = (envmap ? 1u : 0u) | (specular ? 2u : 0u) | 4u | (hasEmissive ? 0x70u : 0u) | 0x80u;
		for (std::size_t c = 0; c < 3; ++c)
			shading.emitColor[c] = hasEmissive ? a_inputs.emissive[c] : 0.0f;
		// As Linear Lighting's LightingGeometryUpload, times its emissive multiplier too.
		if (a_units.space && hasEmissive)
			DCLF::Integrations::LinearLighting::ToWorking(*a_units.space, shading.emitColor);
		for (float& c : shading.emitColor)
			c *= a_inputs.emissiveMult * a_units.scale;
		shading.ssrSpecular = specular ? a_inputs.specularLODFade : 0.0f;
		a_out.padding = 0u;
		std::ranges::fill(a_out.featureBlock, 0.0f);
		if (Api::DerivesShading(a_inputs.flags))
			Api::DeriveShading(a_fadeNode, a_out.featureBlock);
	}

	std::size_t ConstantGroupSize(const StageLayout& a_layout, std::span<const std::uint8_t> a_table, std::uint64_t a_variables, std::uint32_t a_firstVariable)
	{
		std::size_t end = 0;
		for (std::uint32_t i = 0; i < a_layout.count; ++i)
			if (const auto offset = OffsetOf(a_table, a_variables, i, a_firstVariable); offset != ~0u)
				end = std::max<std::size_t>(end, (offset + a_layout.size[i]) * 4);
		return (end + 15) & ~std::size_t(15);
	}

	std::size_t PackConstantGroup(const ConstantBlock& a_block, const StageLayout& a_layout, std::span<const std::uint8_t> a_table, std::uint64_t a_variables,
		std::uint32_t a_firstVariable, std::span<std::byte> a_out)
	{
		const std::size_t size = ConstantGroupSize(a_layout, a_table, a_variables, a_firstVariable);
		if (size > a_out.size())
			return 0;
		std::memset(a_out.data(), 0, size);
		for (std::uint32_t i = 0; i < a_layout.count; ++i) {
			const auto offset = OffsetOf(a_table, a_variables, i, a_firstVariable);
			if (offset == ~0u)
				continue;
			for (std::uint32_t c = 0; c < a_layout.size[i]; ++c)
				if (a_block.Written(a_layout.offset[i] + c))
					std::memcpy(a_out.data() + (offset + c) * 4, &a_block.floats[a_layout.offset[i] + c], 4);
		}
		return size;
	}
}
