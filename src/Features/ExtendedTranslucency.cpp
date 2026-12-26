#include "ExtendedTranslucency.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../I18n/I18n.h"
#include "../ShaderCache.h"
#include "../State.h"
#include "../Util.h"

#define I18N_KEY_PREFIX "feature.extended_translucency."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedTranslucency::Settings,
	AlphaMode,
	AlphaReduction,
	AlphaSoftness,
	AlphaStrength,
	ThreadThickness,
	StretchStrength,
	UseNormalMap,
	GlassIOR,
	SkinnedOnly);

const RE::BSFixedString ExtendedTranslucency::NiExtraDataName_AnisotropicAlphaMaterial = "AnisotropicAlphaMaterial";
const RE::BSFixedString ExtendedTranslucency::NiExtraDataName_UVScale = "ExtendedTranslucencyUVScale";

namespace
{
	struct MeshUVScaleEntry
	{
		uint32_t vertexCount = 0;
		uint32_t triangleCount = 0;
		uint64_t vertexHash = 0;
		float lu0 = 0.0f;
		float lv0 = 0.0f;
	};

	std::mutex g_uvScaleCacheMutex;
	std::unordered_map<const void*, MeshUVScaleEntry> g_uvScaleCache;
	constexpr size_t kMaxUVScaleCacheEntries = 4096;

	RE::NiPoint3 ReadVertexPosition(const uint8_t* a_vertex, bool a_fullPrecision)
	{
		RE::NiPoint3 pos{};
		if (a_fullPrecision) {
			std::memcpy(&pos.x, a_vertex, 3 * sizeof(float));
		} else {
			using DirectX::PackedVector::XMConvertHalfToFloat;
			uint16_t halves[3];
			std::memcpy(halves, a_vertex, sizeof(halves));
			pos.x = XMConvertHalfToFloat(halves[0]);
			pos.y = XMConvertHalfToFloat(halves[1]);
			pos.z = XMConvertHalfToFloat(halves[2]);
		}
		return pos;
	}

	std::pair<float, float> ReadVertexUV(const uint8_t* a_vertex, uint32_t a_uvOffset)
	{
		using DirectX::PackedVector::XMConvertHalfToFloat;
		uint16_t halves[2];
		std::memcpy(halves, a_vertex + a_uvOffset, sizeof(halves));
		return { XMConvertHalfToFloat(halves[0]), XMConvertHalfToFloat(halves[1]) };
	}

	float WeightedPercentile(std::vector<std::pair<float, float>>& a_samples, float a_fraction)
	{
		if (a_samples.empty()) {
			return 0.0f;
		}
		std::sort(a_samples.begin(), a_samples.end(), [](const auto& a_lhs, const auto& a_rhs) {
			return a_lhs.first < a_rhs.first;
		});

		double totalWeight = 0.0;
		for (const auto& [val, weight] : a_samples) {
			totalWeight += static_cast<double>(weight);
		}
		if (totalWeight <= 0.0) {
			return 0.0f;
		}

		const double target = totalWeight * static_cast<double>(a_fraction);
		double acc = 0.0;
		for (const auto& [val, weight] : a_samples) {
			acc += static_cast<double>(weight);
			if (acc >= target) {
				return val;
			}
		}
		return a_samples.back().first;
	}

	// Computes the mesh's baseline unstretched model-units-per-UV scale (Lu0, Lv0) using the UV-area-weighted
	// 25th percentile of triangle Jacobian lengths, cached once per vertex buffer.
	std::pair<float, float> GetOrComputeMeshUVScale(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry) {
			return { 0.0f, 0.0f };
		}

		// Allow explicit modder override via NiFloatExtraData("ExtendedTranslucencyUVScale")
		if (const auto* extra = a_geometry->GetExtraData(ExtendedTranslucency::NiExtraDataName_UVScale)) {
			static const REL::Relocation<const RE::NiRTTI*> niFloatExtraDataRTTI{ RE::NiFloatExtraData::Ni_RTTI };
			if (extra->GetRTTI() == niFloatExtraDataRTTI.get()) {
				const float explicitScale = static_cast<const RE::NiFloatExtraData*>(extra)->value;
				if (std::isfinite(explicitScale) && explicitScale > 1e-4f) {
					return { explicitScale, explicitScale };
				}
			}
		}

		auto* triShape = a_geometry->AsTriShape();
		if (!triShape) {
			return { 0.0f, 0.0f };
		}

		const auto& geomData = a_geometry->GetGeometryRuntimeData();
		RE::BSGraphics::TriShape* meshData = geomData.rendererData;
		uint32_t vertexCount = triShape->GetTrishapeRuntimeData().vertexCount;
		uint32_t totalTriangles = triShape->GetTrishapeRuntimeData().triangleCount;
		bool useSkinPartitions = false;
		RE::NiSkinPartition* skinPart = nullptr;

		if ((!meshData || !meshData->rawVertexData || !meshData->rawIndexData || totalTriangles == 0) &&
			geomData.skinInstance && geomData.skinInstance->skinPartition) {
			skinPart = geomData.skinInstance->skinPartition.get();
			if (skinPart->numPartitions > 0) {
				uint32_t skinTriangles = 0;
				for (uint32_t p = 0; p < skinPart->numPartitions; ++p) {
					const auto& part = skinPart->partitions[p];
					skinTriangles += part.triangles;
					if (!meshData && part.buffData && part.buffData->rawVertexData) {
						meshData = part.buffData;
					}
				}
				if (meshData && meshData->rawVertexData && skinTriangles > 0 && skinPart->vertexCount > 0) {
					vertexCount = skinPart->vertexCount;
					totalTriangles = skinTriangles;
					useSkinPartitions = true;
				}
			}
		}

		if (!meshData || !meshData->rawVertexData || !meshData->vertexBuffer || vertexCount < 3 || totalTriangles == 0) {
			return { 0.0f, 0.0f };
		}

		using Vertex = RE::BSGraphics::Vertex;
		const auto& desc = meshData->vertexDesc;
		const uint32_t stride = static_cast<uint32_t>(std::bit_cast<uint64_t>(desc) & 0xFu) * sizeof(uint32_t);
		if (!desc.HasFlag(Vertex::VF_VERTEX) || !desc.HasFlag(Vertex::VF_UV) || stride < 12) {
			return { 0.0f, 0.0f };
		}

		const uint32_t uvOffset = desc.GetAttributeOffset(Vertex::VA_TEXCOORD0);
		const bool fullPrecision = uvOffset ? (uvOffset >= 16) : (desc.HasFlag(Vertex::VF_FULLPREC) || stride >= 16);
		const uint32_t posSize = fullPrecision ? 12u : 6u;
		if (uvOffset < posSize || uvOffset + sizeof(uint32_t) > stride) {
			return { 0.0f, 0.0f };
		}

		// Quick content fingerprint from first vertex to guard against recycled vertexBuffer addresses
		uint64_t vertexHash = 0;
		const size_t hashBytes = std::min<size_t>(stride, sizeof(vertexHash));
		std::memcpy(&vertexHash, meshData->rawVertexData, hashBytes);

		const void* cacheKey = meshData->vertexBuffer;
		{
			std::scoped_lock lock(g_uvScaleCacheMutex);
			if (const auto it = g_uvScaleCache.find(cacheKey); it != g_uvScaleCache.end()) {
				const auto& entry = it->second;
				if (entry.vertexCount == vertexCount && entry.triangleCount == totalTriangles && entry.vertexHash == vertexHash) {
					return { entry.lu0, entry.lv0 };
				}
			}
		}

		constexpr uint32_t kMaxSampledTriangles = 2048;
		const uint32_t triStep = std::max<uint32_t>(1, totalTriangles / kMaxSampledTriangles);
		const uint8_t* rawVerts = meshData->rawVertexData;

		std::vector<std::pair<float, float>> samplesU;
		std::vector<std::pair<float, float>> samplesV;
		samplesU.reserve(std::min(totalTriangles, kMaxSampledTriangles));
		samplesV.reserve(std::min(totalTriangles, kMaxSampledTriangles));

		auto sampleTriangleList = [&](const uint16_t* a_indices, uint32_t a_triCount) {
			if (!a_indices || a_triCount == 0) {
				return;
			}
			for (uint32_t t = 0; t < a_triCount; t += triStep) {
				const uint32_t i0 = a_indices[t * 3 + 0];
				const uint32_t i1 = a_indices[t * 3 + 1];
				const uint32_t i2 = a_indices[t * 3 + 2];
				if (i0 >= vertexCount || i1 >= vertexCount || i2 >= vertexCount) {
					continue;
				}

				const uint8_t* v0 = rawVerts + static_cast<size_t>(i0) * stride;
				const uint8_t* v1 = rawVerts + static_cast<size_t>(i1) * stride;
				const uint8_t* v2 = rawVerts + static_cast<size_t>(i2) * stride;

				const RE::NiPoint3 p0 = ReadVertexPosition(v0, fullPrecision);
				const RE::NiPoint3 p1 = ReadVertexPosition(v1, fullPrecision);
				const RE::NiPoint3 p2 = ReadVertexPosition(v2, fullPrecision);
				const auto [u0, w0] = ReadVertexUV(v0, uvOffset);
				const auto [u1, w1] = ReadVertexUV(v1, uvOffset);
				const auto [u2, w2] = ReadVertexUV(v2, uvOffset);

				const float du1 = u1 - u0;
				const float dv1 = w1 - w0;
				const float du2 = u2 - u0;
				const float dv2 = w2 - w0;
				const float det = du1 * dv2 - dv1 * du2;
				if (!std::isfinite(det) || std::abs(det) < 1e-8f) {
					continue;
				}

				const RE::NiPoint3 dp1 = p1 - p0;
				const RE::NiPoint3 dp2 = p2 - p0;
				const float invDet = 1.0f / det;

				const RE::NiPoint3 ju = (dp1 * dv2 - dp2 * dv1) * invDet;
				const RE::NiPoint3 jv = (dp2 * du1 - dp1 * du2) * invDet;
				const float lenU = ju.Length();
				const float lenV = jv.Length();
				const float uvArea = 0.5f * std::abs(det);

				if (std::isfinite(lenU) && std::isfinite(lenV) && lenU > 1e-4f && lenV > 1e-4f && uvArea > 0.0f) {
					samplesU.emplace_back(lenU, uvArea);
					samplesV.emplace_back(lenV, uvArea);
				}
			}
		};

		if (useSkinPartitions) {
			for (uint32_t p = 0; p < skinPart->numPartitions; ++p) {
				const auto& part = skinPart->partitions[p];
				const uint16_t* partIndices = (part.buffData && part.buffData->rawIndexData) ? part.buffData->rawIndexData : part.triList;
				sampleTriangleList(partIndices, part.triangles);
			}
		} else {
			sampleTriangleList(meshData->rawIndexData, totalTriangles);
		}

		// Lower quartile (25th percentile) locks onto the relaxed/unstretched regions (e.g. ankle/hem)
		// while ignoring degenerate sliver triangles.
		const float lu0 = WeightedPercentile(samplesU, 0.25f);
		const float lv0 = WeightedPercentile(samplesV, 0.25f);

		{
			std::scoped_lock lock(g_uvScaleCacheMutex);
			if (g_uvScaleCache.size() >= kMaxUVScaleCacheEntries) {
				g_uvScaleCache.clear();
			}
			g_uvScaleCache[cacheKey] = MeshUVScaleEntry{
				vertexCount,
				totalTriangles,
				vertexHash,
				lu0,
				lv0
			};
		}

		return { lu0, lv0 };
	}

	bool IsUVStretchMode(uint32_t a_mode)
	{
		return a_mode == ExtendedTranslucency::MaterialModel::AnisotropicFabricUVStretch ||
		       a_mode == ExtendedTranslucency::MaterialModel::IsotropicFiberWebUVStretch;
	}

	bool IsDynamicStretchMode(uint32_t a_mode)
	{
		return a_mode == ExtendedTranslucency::MaterialModel::AnisotropicFabricDynamicStretch;
	}

	bool IsRefinedFabricMode(uint32_t a_mode)
	{
		return a_mode >= ExtendedTranslucency::MaterialModel::AnisotropicFabricRefined &&
		       a_mode <= ExtendedTranslucency::MaterialModel::IsotropicFiberWebUVStretch;
	}

	bool IsRefined2DMode(uint32_t a_mode)
	{
		return a_mode >= ExtendedTranslucency::MaterialModel::AnisotropicFabricRefined &&
		       a_mode <= ExtendedTranslucency::MaterialModel::AnisotropicFabricDynamicStretch;
	}
}

void ExtendedTranslucency::BSLightingShader_SetupGeometry(RE::BSRenderPass* pass)
{
	auto& permutation = globals::state->permutationData;

	auto SetFeatureDescriptor = [&permutation](uint32_t material) {
		static constexpr uint32_t mask = ExtraFeatureDescriptorMask << ExtraFeatureDescriptorShift;
		static constexpr uint32_t shift = ExtraFeatureDescriptorShift;
		permutation.ExtraFeatureDescriptor = (permutation.ExtraFeatureDescriptor & ~mask) | ((material & ExtraFeatureDescriptorMask) << shift);
	};

	// Clear the ExtraFeatureDescriptor and stretch constants to disable this effect by default
	SetFeatureDescriptor(MaterialModel::DescriptorDisabled);
	permutation.ExtendedTranslucencyInvUVScaleU = 0.0f;
	permutation.ExtendedTranslucencyInvUVScaleV = 0.0f;
	permutation.ExtendedTranslucencyInvWorldScale = 1.0f;

	const auto& geomData = pass->geometry->GetGeometryRuntimeData();
	auto& property0 = geomData.alphaProperty;
	auto& property1 = geomData.shaderProperty;
	auto* property2 = pass->shaderProperty;
	auto alphaProperty = property0 && property0->GetRTTI() == globals::rtti::NiAlphaPropertyRTTI.get() ? static_cast<RE::NiAlphaProperty*>(property0.get()) : nullptr;
	auto lightProperty = property1 && property1->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get() ? static_cast<RE::BSLightingShaderProperty*>(property1.get()) : nullptr;
	auto passProperty = property2 && property2->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get() ? static_cast<RE::BSLightingShaderProperty*>(property2) : nullptr;

	bool hasAlpha = (passProperty && passProperty->alpha < 0.999f) ||
	                (lightProperty && lightProperty->alpha < 0.999f) ||
	                (alphaProperty && alphaProperty->GetAlphaBlending());

	// This effect only matters when alpha property exists and blending is enabled.
	// Geometries with alpha < 1 have an implicit alpha blend property.
	if (!hasAlpha) {
		return;
	}

	uint32_t descriptorMaterial = MaterialModel::DescriptorDisabled;
	uint32_t effectiveMaterial = MaterialModel::Disabled;

	const auto* data = pass->geometry->GetExtraData(NiExtraDataName_AnisotropicAlphaMaterial);
	if (!data) {
		// If there is no extra data for explicit settings, use the default material model from global user settings
		// and respect the SkinnedOnly setting.
		const auto& feature = globals::features::extendedTranslucency;
		const bool isAdditiveBlend = alphaProperty && alphaProperty->GetAlphaBlending() &&
		                             alphaProperty->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne;
		const bool skipAdditive = isAdditiveBlend && feature.settings.AlphaMode >= MaterialModel::AnisotropicFabricRefined;

		if (!skipAdditive && (!feature.settings.SkinnedOnly || geomData.skinInstance != nullptr)) {
			descriptorMaterial = MaterialModel::DescriptorUseDefault;
			effectiveMaterial = feature.settings.AlphaMode;
		}
	} else {
		// Read explicit material model from extra data
		if (data->GetRTTI() == globals::rtti::NiIntegerExtraDataRTTI.get()) {
			const int32_t rawValue = static_cast<const RE::NiIntegerExtraData*>(data)->value;
			if (rawValue > 0 && static_cast<uint32_t>(rawValue) < MaterialModel::Count) {
				descriptorMaterial = static_cast<uint32_t>(rawValue);
				effectiveMaterial = descriptorMaterial;
			} else {
				descriptorMaterial = MaterialModel::DescriptorDisabled;
				effectiveMaterial = MaterialModel::Disabled;
			}
		} else {
			// logging is too expensive here, treat type error as disable, should only happen for modders
		}
	}

	SetFeatureDescriptor(descriptorMaterial);

	// Upload per-draw stretch constants only for stretch-enabled modes to avoid unnecessary CB updates
	if (IsUVStretchMode(effectiveMaterial) || IsDynamicStretchMode(effectiveMaterial)) {
		float worldScale = (geomData.skinInstance && geomData.skinInstance->rootParent) ?
		                       geomData.skinInstance->rootParent->world.scale :
		                       pass->geometry->world.scale;
		if (!std::isfinite(worldScale) || worldScale <= 1e-4f) {
			worldScale = 1.0f;
		}
		permutation.ExtendedTranslucencyInvWorldScale = 1.0f / worldScale;

		if (IsUVStretchMode(effectiveMaterial)) {
			const auto [lu0, lv0] = GetOrComputeMeshUVScale(pass->geometry);
			if (lu0 > 1e-4f && lv0 > 1e-4f) {
				float texScaleU = 1.0f;
				float texScaleV = 1.0f;
				auto* activeShaderProp = passProperty ? passProperty : lightProperty;
				if (activeShaderProp && activeShaderProp->material) {
					const auto& scale = activeShaderProp->material->texCoordScale[0];
					if (std::isfinite(scale.x) && std::abs(scale.x) > 1e-4f) {
						texScaleU = std::abs(scale.x);
					}
					if (std::isfinite(scale.y) && std::abs(scale.y) > 1e-4f) {
						texScaleV = std::abs(scale.y);
					}
				}
				permutation.ExtendedTranslucencyInvUVScaleU = texScaleU / (lu0 * worldScale);
				permutation.ExtendedTranslucencyInvUVScaleV = texScaleV / (lv0 * worldScale);
			}
		}
	}
}

struct ExtendedTranslucency::Hooks
{
	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
		{
			ExtendedTranslucency::BSLightingShader_SetupGeometry(Pass);
			func(This, Pass, RenderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		logger::info("[ExtendedTranslucency] Installed hooks - BSLightingShader_SetupGeometry");
	}
};

void ExtendedTranslucency::PostPostLoad()
{
	Hooks::Install();
}

void ExtendedTranslucency::DrawSettings()
{
	const char* AlphaModeNames[] = {
		T(TKEY("alpha_mode_disabled"), "0 - Disabled"),
		T(TKEY("alpha_mode_rim_edge"), "1 - Rim Edge (Legacy)"),
		T(TKEY("alpha_mode_isotropic_fabric"), "2 - Isotropic Fabric (Legacy)"),
		T(TKEY("alpha_mode_anisotropic_fabric"), "3 - Anisotropic Fabric (Legacy)"),
		T(TKEY("alpha_mode_anisotropic_fabric_refined"), "4 - Anisotropic Fabric (Refined)"),
		T(TKEY("alpha_mode_anisotropic_fabric_uv_stretch"), "5 - Anisotropic Fabric (UV Stretch)"),
		T(TKEY("alpha_mode_anisotropic_fabric_dynamic_stretch"), "6 - Anisotropic Fabric (Dynamic Stretch)"),
		T(TKEY("alpha_mode_isotropic_fiber_web"), "7 - Isotropic Fiber Web"),
		T(TKEY("alpha_mode_isotropic_fiber_web_uv_stretch"), "8 - Isotropic Fiber Web (UV Stretch)"),
		T(TKEY("alpha_mode_beer_lambert_slab"), "9 - Beer-Lambert Slab"),
		T(TKEY("alpha_mode_dielectric_glass"), "10 - Dielectric Glass"),
	};

	static constexpr int AlphaModeSize = static_cast<int>(std::size(AlphaModeNames));
	static_assert(AlphaModeSize == static_cast<int>(MaterialModel::Count));

	bool changed = false;
	if (ImGui::Combo(T(TKEY("default_material_model"), "Default Material Model"), (int*)&settings.AlphaMode, AlphaModeNames, AlphaModeSize)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("default_material_model_tooltip"),
							  "Adjusts translucent surface opacity based on your viewing angle.\n"
							  "  - 0 Disabled: Flat alpha, no view-angle adjustment.\n"
							  "  - 1..3 Legacy modes: Original formulas kept unchanged for compatibility and comparison.\n"
							  "  - 4 Anisotropic Fabric (Refined): Exact 2D elliptical multi-ply woven threads without stretching.\n"
							  "  - 5 Anisotropic Fabric (UV Stretch): Refined 2D fabric with static + dynamic stretch deduced from UV-to-world scale.\n"
							  "  - 6 Anisotropic Fabric (Dynamic Stretch): Refined 2D fabric with skeletal animation stretch (WorldPosition vs ModelPosition).\n"
							  "  - 7 Isotropic Fiber Web: Azimuth-averaged planar cylindrical fibers (felt, gauze, non-woven cloth), respects normal map.\n"
							  "  - 8 Isotropic Fiber Web (UV Stretch): Isotropic fiber web with UV-to-world areal stretch.\n"
							  "  - 9 Beer-Lambert Slab: Homogeneous absorbing/scattering layer, smooth to grazing.\n"
							  "  - 10 Dielectric Glass: Thin glass/acrylic pane using Snell refraction and double-interface Schlick Fresnel."));
	}
	if (ImGui::Checkbox(T(TKEY("skinned_mesh_only"), "Skinned Mesh Only"), &settings.SkinnedOnly)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("skinned_mesh_only_tooltip"), "Control if this effect should only apply to skinned mesh. Check this option if you are seeing undesired effects on random objects."));
	}

	if (ImGui::SliderFloat(T(TKEY("transparency_increase"), "Transparency Increase"), &settings.AlphaReduction, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("transparency_increase_tooltip"), "Translucent material will make the material more opaque on average, which could be different from the intent. Reduce the alpha to counter this effect and increase the dynamic range of the output."));
	}

	if (ImGui::SliderFloat(T(TKEY("softness"), "Softness"), &settings.AlphaSoftness, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("softness_tooltip"), "Control the softness of the alpha increase. In refined fabric modes, smoothly transitions from crisp single-ply opaque threads (0) to soft multi-ply / Beer-Lambert yarns (1)."));
	}

	if (ImGui::SliderFloat(T(TKEY("blend_weight"), "Blend Weight"), &settings.AlphaStrength, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("blend_weight_tooltip"), "Control the blend back toward the original flat alpha (0 = full effect, 1 = original flat alpha)."));
	}

	if (IsRefinedFabricMode(settings.AlphaMode)) {
		if (ImGui::SliderFloat(T(TKEY("thread_thickness"), "Thread Thickness"), &settings.ThreadThickness, 0.1f, 1.5f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("thread_thickness_tooltip"), "Cross-sectional thickness-to-width ratio of woven threads (1.0 = circular yarn, <1.0 = flattened woven silk/nylon ribbons, >1.0 = thick knit)."));
		}
	}

	if (IsRefined2DMode(settings.AlphaMode)) {
		bool useNormalMap = settings.UseNormalMap != 0;
		if (ImGui::Checkbox(T(TKEY("use_normal_map"), "Use Normal Map"), &useNormalMap)) {
			settings.UseNormalMap = useNormalMap ? 1u : 0u;
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("use_normal_map_tooltip"), "Align the 2D fabric tangent basis to the normal-mapped surface normal so cloth folds and wrinkles increase local opacity."));
		}
	}

	if (IsUVStretchMode(settings.AlphaMode) || IsDynamicStretchMode(settings.AlphaMode)) {
		if (ImGui::SliderFloat(T(TKEY("stretch_strength"), "Stretch Strength"), &settings.StretchStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("stretch_strength_tooltip"), "Controls how strongly fabric stretching opens thread gaps and increases sheerness (1.0 = geometric pitch opening, >1.0 = adds yarn thinning)."));
		}
	}

	if (settings.AlphaMode == MaterialModel::DielectricGlass) {
		if (ImGui::SliderFloat(T(TKEY("glass_ior"), "Glass IOR"), &settings.GlassIOR, 1.1f, 2.4f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("glass_ior_tooltip"), "Refractive index for Dielectric Glass mode (1.33 = water, 1.49 = acrylic, 1.52 = crown glass, 1.8+ = crystal)."));
		}
	}
}

void ExtendedTranslucency::LoadSettings(json& o_json)
{
	settings = o_json;
	const Settings defaults{};
	if (settings.AlphaMode >= MaterialModel::Count) {
		settings.AlphaMode = defaults.AlphaMode;
	}
	settings.AlphaReduction = Util::ClampFinite(settings.AlphaReduction, defaults.AlphaReduction, 0.0f, 1.0f);
	settings.AlphaSoftness = Util::ClampFinite(settings.AlphaSoftness, defaults.AlphaSoftness, 0.0f, 1.0f);
	settings.AlphaStrength = Util::ClampFinite(settings.AlphaStrength, defaults.AlphaStrength, 0.0f, 1.0f);
	settings.ThreadThickness = Util::ClampFinite(settings.ThreadThickness, defaults.ThreadThickness, 0.1f, 1.5f);
	settings.StretchStrength = Util::ClampFinite(settings.StretchStrength, defaults.StretchStrength, 0.0f, 2.0f);
	settings.UseNormalMap = settings.UseNormalMap ? 1u : 0u;
	settings.GlassIOR = Util::ClampFinite(settings.GlassIOR, defaults.GlassIOR, 1.1f, 2.4f);
}

void ExtendedTranslucency::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ExtendedTranslucency::RestoreDefaultSettings()
{
	settings = {};
}

#undef I18N_KEY_PREFIX
