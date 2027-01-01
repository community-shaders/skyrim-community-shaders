#pragma once

// The Lighting shader's constant layout and DCLF's per-object rows. Sample* read the engine on the thread that captures it.

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"

namespace DCLF::Integrations::LinearLighting
{
	struct WorkingSpace;
}

namespace SceneRenderer
{
	namespace Extensions
	{
		struct MaterialContributorSamples;
	}

	/** @brief Constant groups, b0-b2 in Lighting.hlsl. */
	inline constexpr std::uint32_t kPerTechnique = 0;
	inline constexpr std::uint32_t kPerMaterial = 1;
	inline constexpr std::uint32_t kPerGeometry = 2;

	inline constexpr std::uint32_t kVSWorld = VSVariable("World");
	inline constexpr std::uint32_t kVSPreviousWorld = VSVariable("PreviousWorld");
	inline constexpr std::uint32_t kVSTextureProj = VSVariable("TextureProj");          // ProjectedUV, per object
	inline constexpr std::uint32_t kVSLeftEyeCenter = VSVariable("LeftEyeCenter");      // first PerMaterial VS variable
	inline constexpr std::uint32_t kVSTexcoordOffset = VSVariable("TexcoordOffset");    // the draws read the frame's (Features/TextureTransforms)
	inline constexpr std::uint32_t kVSHighDetailRange = VSVariable("HighDetailRange");  // first PerTechnique VS variable
	inline constexpr std::uint32_t kPSNumLights = PSVariable("NumLightNumShadowLight");
	inline constexpr std::uint32_t kPSPointLightPosition = PSVariable("PointLightPosition");
	inline constexpr std::uint32_t kPSPointLightColor = PSVariable("PointLightColor");
	inline constexpr std::uint32_t kPSDirLightDirection = PSVariable("DirLightDirection");  // first PerGeometry PS variable
	inline constexpr std::uint32_t kPSMaterialData = PSVariable("MaterialData");
	inline constexpr std::uint32_t kPSEmitColor = PSVariable("EmitColor");
	inline constexpr std::uint32_t kPSShadowLightMaskSelect = PSVariable("ShadowLightMaskSelect");
	inline constexpr std::uint32_t kPSProjectedUVParams = PSVariable("ProjectedUVParams");  // ProjectedUV, per object: params, colour, globals
	inline constexpr std::uint32_t kPSSSRParams = PSVariable("SSRParams");
	inline constexpr std::uint32_t kPSFogColor = PSVariable("FogColor");          // first PerTechnique PS variable
	inline constexpr std::uint32_t kPSLODTexParams = PSVariable("LODTexParams");  // first PerMaterial PS variable

	constexpr std::uint64_t VariableBits(std::uint32_t a_first, std::uint32_t a_last)
	{
		return ((a_last >= 63 ? ~0ull : ((1ull << (a_last + 1)) - 1))) & ~((1ull << a_first) - 1);
	}

	/** @brief The variables of each group. */
	inline constexpr std::uint64_t kVSGroups[3] = { VariableBits(12, 15), VariableBits(9, 11), VariableBits(0, 8) | (1ull << 16) };
	inline constexpr std::uint64_t kPSGroups[3] = { (1ull << 11) | (1ull << 19) | (1ull << 20), VariableBits(21, 50), VariableBits(0, 10) | VariableBits(12, 18) };
	/** @brief The only variable at place 0. */
	inline constexpr std::uint32_t kVSFirstVariable[3] = { kVSHighDetailRange, kVSLeftEyeCenter, kVSWorld };
	inline constexpr std::uint32_t kPSFirstVariable[3] = { kPSFogColor, kPSLODTexParams, kPSDirLightDirection };

	inline constexpr std::uint32_t kVSEyePosition = VSVariable("EyePosition");
	// The bindless pixel stage reads these from PS b13 (DCLFFrameLighting), so no pipeline's block changes with the sun.
	inline constexpr std::uint32_t kFrameLightingRegister = 13;
	inline constexpr std::uint32_t kFrameLightingRows = 6;
	using FrameLighting = std::array<float, kFrameLightingRows * 4>;
	// The vertex stage reads the fog from VS b13 (DCLFFrameFog).
	inline constexpr std::uint32_t kFrameFogRegister = 13;
	inline constexpr std::uint32_t kFrameFogRows = 3;
	using FrameFog = std::array<float, kFrameFogRows * 4>;
	/** @brief The fog as the engine's SetupTechnique makes it. The engine leaves FogFarColor's w as whatever was on its stack, so a_out keeps its own. */
	void WriteFrameFog(const TechniqueInputs& a_inputs, FrameFog& a_out);

	struct BindlessPlacement;
	struct BindlessShading;

	/** @brief Each Lighting variable's first float in its group. Must match Lighting.hlsl's packoffsets. 0 also means undeclared, except for a group's first. */
	std::span<const std::uint8_t> LightingVSPlaces();
	/** @brief By pixel descriptor, since TruePBR declares its own material rows. */
	std::span<const std::uint8_t> LightingPSPlaces(std::uint32_t a_pixelDescriptor);
	/** @brief The places of a key's shaders: Lighting's, or its material port's. Empty when they declare no constant blocks. */
	std::span<const std::uint8_t> ConstantPlaces(const PipelineKey& a_key, bool a_pixel);
	/** @brief The same for every key of a material kind and pass descriptor. */
	std::span<const std::uint8_t> MaterialPlaces(std::uint8_t a_kind, std::uint32_t a_pass, bool a_pixel);

	/** @brief Unwritten components become 0. Returns the bytes spanned. */
	std::size_t PackConstantGroup(const ConstantBlock& a_block, const StageLayout& a_layout, std::span<const std::uint8_t> a_table, std::uint64_t a_variables,
		std::uint32_t a_firstVariable, std::span<std::byte> a_out);

	/** @brief Row-major, the engine's fixed rotation about Z. No translation: SetupGeometry adds the eye and AE 106462 takes it away again. */
	inline constexpr std::array<float, 16> kProjectedUvProjection{ 0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

	/** @brief Per-frame inputs to the objects' extras. The vertex part goes to VS b13 c3-c7, the pixel part to PS b13 c16. */
	struct ExtrasFrame
	{
		// The land blend position in xy, and in z 1 while loaded land may fade to its LOD diffuse.
		float landBlend[4]{};
		// TextureProj's rows are the columns of World x this, or this alone for Envmap.
		std::array<float, 16> projection = kProjectedUvProjection;
		// ProjectedUVParams3 (AE 107327): diffuse and detail tiling, 0, and the projected-normals switch.
		float projectedGlobals[4]{};
	};
	static_assert(sizeof(ExtrasFrame) == 96);
	inline constexpr std::size_t kExtrasFrameVertexBytes = offsetof(ExtrasFrame, projectedGlobals);
	/** @brief What SetupTechnique and SetupGeometry give every pipeline alike. At VS b13, after the extras' rows. Mirrors DCLFFrameFog. */
	struct LightingFrameVertex
	{
		float highDetailRange[4]{};  // its centre absolute
	};
	/** @brief The same for the pixel stage, at PS b13 after the features' rows. Mirrors DCLFFrameLighting. */
	struct LightingFramePixel
	{
		float ssrParams[4]{};         // xy: the smoothstep's edges
		float shadowMaskOffset[4]{};  // xy: the mask's inverse size
		float worldMapOverlay[4]{};
		float fogColor[4]{};  // w: 1 / the frame buffer range
	};
	/** @brief Render thread. a_highDetailRange is the drawn tables', so the distant land is lowered under the loaded cells they hold. */
	LightingFrameVertex SampleLightingFrameVertex(const std::array<float, 4>& a_highDetailRange);
	LightingFramePixel SampleLightingFramePixel(const FrameFog& a_fog);

	/** @brief Game side. */
	void CaptureExtrasInputs(std::array<float, 3>& a_landBlend, std::array<float, 4>& a_projectedGlobals);
	/** @brief Render thread. */
	ExtrasFrame SampleExtrasFrame();
	/** @brief How TextureProj is made: World x projection, projection alone (Envmap), or the shape's materialProjection. Shares the land blend row's x. */
	inline constexpr float kTextureProjWorld = 0.0f, kTextureProjProjection = 1.0f, kTextureProjShape = 2.0f;
	/** @brief Writes a ProjectedUV pass's rows as SetupGeometry and AE 107327 make them. Returns their kTextureProj*. */
	float WriteProjectedRows(const SceneCapture::LeafView& a_leaf, const SceneCapture::PropertyRecord& a_property, std::uint32_t a_technique, std::span<float, kExtraRows * 4> a_rows);

	/** @brief One object's record: what changes only with its structure. */
	struct BindlessObject
	{
		// Light Limit Fix's room index (PS b3). The alpha test reference below is PS b11's.
		std::int32_t ancestorValue;
		// kRecord* bits. Bits 9-31 hold the fade root slot + 1.
		std::uint32_t recordFlags;
		float alphaTestRef;
		// The LOD fades the pass applies while its fade node allows them. Otherwise the shading row's MaterialData has them.
		std::uint32_t lodFades;
		// Zero, except for a table family's reference, such as TreeWind's tree slot and generation in words 10-11.
		std::uint32_t featureBlock[8];
		// Current and previous palette rows in VS t122, three per bone. Zero without a skin.
		std::uint32_t boneOffset;
		std::uint32_t previousBoneOffset;
		std::uint32_t boneRows;
		// The object's rows in t126, or 0.
		std::uint32_t extraOffset;
	};
	static_assert(sizeof(BindlessObject) == 64);

	/** @brief One object's shading (PS t121): what its property's controllers and fades animate, and its actor's wetness. */
	struct BindlessShading
	{
		// SSRParams.w is in the last float.
		ObjectShading shading;
		// Advanced Skin's, PS b7. Zero without an owning actor.
		float skinPerGeometry[4];
		// A bit per float SetupGeometry writes, for CPU comparisons only.
		std::uint32_t written;
		// Advanced Skin's row in its material table, zero for the disabled profile.
		std::uint32_t skinMaterial;
		std::uint64_t padding;
		// The feature block. The contribution that claims it derives the first blockWords (TreeWind's TreeParams and WindTimers.xy).
		float featureBlock[8];
		std::uint32_t landscapeSeams[8];  // descriptor index + 1 in the low 20 bits, height maps above (PackHeights). Zero for none.
	};
	static_assert(sizeof(BindlessShading) == 128);

	/** @brief Linear Lighting's conversion of an emissive colour. Rows hold converted colours, so a change samples every row again. */
	struct EmissiveUnits
	{
		const DCLF::Integrations::LinearLighting::WorkingSpace* space = nullptr;  // null while Linear Lighting is off. Never freed.
		float scale = 1.0f;                                                       // for a Lighting property's colour
		bool operator==(const EmissiveUnits&) const = default;
	};
	/** @brief Any thread. */
	EmissiveUnits EmissiveUnitsOf(const Extensions::MaterialContributorSamples& a_samples);

	/**
	 * @brief A Lighting property's shading as SetupGeometry writes it for a_pass, without wetness. Any thread that holds the property.
	 * @param a_geometry the property's, which keeps the fade node the derives get alive. Null gives them none.
	 * @param a_member leaves the fades, which are DCLF's then, out of alpha.
	 * @param a_engineUnits keeps the engine's emissive colour.
	 */
	void SampleShading(const RE::BSGeometry* a_geometry, const RE::BSShaderProperty& a_property, std::uint32_t a_pass, bool a_member, BindlessShading& a_out,
		bool a_engineUnits = false);

	/** @brief What a property's shading row reads. Lighting fills every field, Effect its flags, alphas and emittance, any other its flags and alpha. */
	struct LightingShadingInputs
	{
		std::uint64_t flags = 0;
		float envmapLODFade = 0.0f;
		float specularLODFade = 0.0f;
		float alpha = 1.0f;  // as the last camera's GetRenderPasses left it
		float materialAlpha = 1.0f;
		float refractionPower = 0.0f;
		float emissiveMult = 0.0f;
		float emissive[3]{};
		const void* emissiveKey = nullptr;  // a key, since shared colours change in place
		float portColour[4]{};              // from the property's port (MaterialPortContribution::colourOf)
		bool hasMaterial = false;
		bool hasEmissive = false;
		bool read = false;  // filled by ReadShadingInputs
		bool operator==(const LightingShadingInputs&) const = default;
	};

	/** @brief In a write hook, on the writer's thread. */
	LightingShadingInputs ReadShadingInputs(const RE::BSShaderProperty& a_property);

	/** @brief SampleShading from recorded inputs. Reads no engine memory but a_fadeNode, which Api::DeriveShading reads. */
	void SampleShadingFrom(const LightingShadingInputs& a_inputs, const RE::BSFadeNode* a_fadeNode,
		std::uint32_t a_pass, bool a_member, BindlessShading& a_out, const EmissiveUnits& a_units);

	// Bit 0 is a Lighting object flag's (Api::LightingRecordFlagsOf).
	inline constexpr std::uint32_t kRecordAlphaBlended = 1u << 1;
	// Refraction's RENDER_NORMAL variants, which are not the pipeline's.
	inline constexpr std::uint32_t kRecordRefraction = 1u << 2;
	inline constexpr std::uint32_t kRecordRefractionFalloff = 1u << 3;
	inline constexpr std::uint32_t kRecordRefractionClamp = 1u << 4;
	inline constexpr std::uint32_t kRecordRefractionNoNormals = 1u << 5;
	inline constexpr std::uint32_t kRecordRefractionVertexColors = 1u << 6;
	inline constexpr std::uint32_t kRecordRefractionTwoSided = 1u << 7;
	inline constexpr std::uint32_t RefractionRecordFlagsOf(const PipelineKey& a_key)
	{
		if (!(a_key.rasterFlags & kRasterRefraction))
			return 0u;
		return kRecordRefraction | ((a_key.rasterFlags & kRasterRefractionFalloff) ? kRecordRefractionFalloff : 0u) |
		       ((a_key.rasterFlags & kRasterRefractionClamp) ? kRecordRefractionClamp : 0u) |
		       ((a_key.passDescriptor & (1u << 2)) ? kRecordRefractionNoNormals : 0u) |     // the pass's ModelSpaceNormals
		       ((a_key.passDescriptor & (1u << 0)) ? kRecordRefractionVertexColors : 0u) |  // its VC
		       ((a_key.rasterFlags & kRasterTwoSided) ? kRecordRefractionTwoSided : 0u);
	}
	// Bits 3-7 are shared by refraction, a program family's records and feature object bits, of which a record has one at most.
	/** @brief Effect's Blood permutation, whose AlphaTestRef.x is threshold / 255 whatever the alpha test (AE 107527). */
	inline bool FamilyAlphaRefKey(const PipelineKey& a_key) { return (a_key.passDescriptor & Extensions::FamilyRules(a_key.rasterFlags).records.alphaRefPassBits) != 0; }
	/** @brief None for a Lighting key. */
	inline std::uint32_t FamilyRecordFlagsOf(const PipelineKey& a_key, std::uint32_t a_objectFlags)
	{
		const auto& records = Extensions::FamilyRules(a_key.rasterFlags).records;
		return ((a_objectFlags & kObjectSuppressExternalEmittance) ? records.suppressEmittance : 0u) |
		       (!(a_objectFlags & kObjectAlphaTest) && FamilyAlphaRefKey(a_key) ? records.untestedAlphaRef : 0u);
	}
	inline float AlphaTestRefOf(std::uint32_t a_objectFlags, const PipelineKey* a_key)
	{
		const bool blood = a_key && !(a_objectFlags & kObjectNoBindings) && FamilyAlphaRefKey(*a_key);
		return (a_objectFlags & kObjectAlphaTest) || blood ? ((a_objectFlags >> kObjectAlphaThresholdShift) & 0xFF) / 255.0f : 0.0f;
	}
	/** @brief A decal's draw moves toward the eye, for float error far from the origin and for interior decals, which tie with their host in depth. */
	inline constexpr std::uint32_t kRecordDecalNudge = 1u << 8;
	inline constexpr std::uint32_t DecalRecordFlagsOf(const PipelineKey& a_key) { return (a_key.rasterFlags & kRasterDecalNudge) ? kRecordDecalNudge : 0u; }
	inline constexpr std::uint32_t kRecordFadeRootShift = 9;
	/** @brief With the fade root slot + 1 in bits 9-31. */
	inline std::uint32_t RecordFlagsOf(std::uint32_t a_objectFlags, std::uint32_t a_fadeRoot)
	{
		return Api::LightingRecordFlagsOf(a_objectFlags) | ((a_objectFlags & kObjectAlphaBlended) ? kRecordAlphaBlended : 0u) |
		       (a_fadeRoot < (1u << (32 - kRecordFadeRootShift)) - 1 ? (a_fadeRoot + 1) << kRecordFadeRootShift : 0u);
	}

	/** @brief One object's placement (t123). Positions are absolute, and shaders subtract the drawing camera's eye, so a row serves every camera. */
	struct BindlessPlacement
	{
		float world[12];
		float previousWorld[12];
		// An unknown bound has radius +max.
		float bound[4];
		float sunEntry[4];
		// The centre for the fade-out tests and the LOD fades.
		float lodFadeNode[4];
		// A blended leaf under a BSOrderedNode draws in that node's group by depth and child order (AE 106585): the node's bound centre, and in
		// w as int bits the leaf's 1-based depth-first ordinal. All 0 otherwise.
		float forwardSort[4];
	};
	static_assert(sizeof(BindlessPlacement) == 160);
	// The bound radius of the player's third-person body after a switch to first person. Every view's cull drops it.
	inline constexpr float kHiddenBoundRadius = -1.0f;
	/** @brief Without a listed root: every cascade takes it. */
	inline constexpr std::array<float, 4> kUnboundedSunEntry{ 0.0f, 0.0f, 0.0f, (std::numeric_limits<float>::max)() };
	/** @brief a_lastFirst: a fading root's parts draw last child first. */
	inline float ForwardSortOrdinal(std::uint32_t a_index, bool a_lastFirst)
	{
		return std::bit_cast<float>((a_lastFirst ? 0xFFFFu - (std::min)(a_index, 0xFFFEu) : a_index) + 1);
	}
	// Must match the shaders' float4 row indices.
	static_assert(offsetof(BindlessPlacement, bound) == 6 * 16 && offsetof(BindlessPlacement, sunEntry) == 7 * 16 && offsetof(BindlessPlacement, lodFadeNode) == 8 * 16 &&
				  offsetof(BindlessPlacement, forwardSort) == 9 * 16);

	/** @brief A palette block's current and previous rows. */
	struct PaletteRows
	{
		std::uint32_t current = 0, previous = 0;
	};
	constexpr PaletteRows PaletteRowsOf(std::uint32_t a_offset, std::uint32_t a_rows) { return { 2 * a_offset, 2 * a_offset + a_rows }; }

	void BuildObjectRecord(const SceneTables& a_tables, std::uint32_t a_objectIndex, BindlessObject& a_out);

	/** @brief A multiple of 16. */
	std::size_t ConstantGroupSize(const StageLayout& a_layout, std::span<const std::uint8_t> a_table, std::uint64_t a_variables, std::uint32_t a_firstVariable);
}
