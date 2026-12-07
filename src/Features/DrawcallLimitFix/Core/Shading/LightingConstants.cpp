// LightingConstants.h's implementations: frame block merges, the frame samples, the object rows and constant-group packing.

#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Shading/GeometryPort.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "Snapshot/FrameCamera.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Extensions/MaterialPorts.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ObjectContributors.h"
#include "Features/DrawcallLimitFix/Integrations/LinearLighting/LinearLighting.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "Snapshot/EngineReads.h"

#include <bit>

#include <cstring>

namespace DCLF
{
	namespace
	{
		// The land blend's globals in BSShaderManager::State (AE 0x142033060, SE 0x141e0ded0), and AE's 0.2.
		constexpr Engine::Offset kStateTimer{ { 390953 }, { 513213 } };             // State+0x20: timerValues[0]
		constexpr Engine::Offset kStateLandFadeSeconds{ { 390972 }, { 513232 } };   // State+0x98: landLOFadeSeconds
		constexpr Engine::Offset kStateOldGridCenterX{ { 390976 }, { 513236 } };    // State+0xa8: oldGridArrayCenter
		constexpr Engine::Offset kStateOldGridCenterY{ { 390977 }, { 513237 } };
		constexpr Engine::Offset kStateGridCenterX{ { 390978 }, { 513238 } };       // State+0xb0: gridArrayCenter
		constexpr Engine::Offset kStateGridCenterY{ { 390979 }, { 513238, 0x4 } };
		constexpr Engine::Offset kStateGridLerpStart{ { 390980 }, { 513239 } };     // State+0xb8: gridArrayLerpStart
		constexpr Engine::Offset kLandFadeFraction{ { 470010 }, {} };               // float 0.2, AE only. SE's code divides by 5.

		void StoreRelative(float* a_out, const float (&a_world)[12], const RE::NiPoint3& a_posAdjust)
		{
			std::memcpy(a_out, a_world, sizeof(a_world));
			a_out[3] = a_world[3] - a_posAdjust.x;
			a_out[7] = a_world[7] - a_posAdjust.y;
			a_out[11] = a_world[11] - a_posAdjust.z;
		}

		// A variable's dword offset in the shader's cbuffer, or ~0 when the permutation lacks it.
		// Reflection also gives 0 for missing variables, so offset 0 only counts for the group's first.
		std::uint32_t OffsetOf(std::span<const std::uint8_t> a_table, std::uint32_t a_variable, std::uint32_t a_firstVariable)
		{
			if (a_variable >= a_table.size())
				return ~0u;
			const std::uint32_t offset = a_table[a_variable];
			return (offset == 0 && a_variable != a_firstVariable) ? ~0u : offset;
		}
	}

	bool SameBindlessGeometry(const GeometryConstants& a_a, const GeometryConstants& a_b)
	{
		for (std::uint32_t stage = 0; stage < 2; ++stage) {
			const auto& layout = stage ? LightingPSLayout() : LightingVSLayout();
			const std::uint64_t read = (stage ? kPSGroups[kPerGeometry] & ~kPSBindlessGeometryUnread : kVSGroups[kPerGeometry] & ~kVSBindlessGeometryUnread);
			const auto& a = stage ? a_a.ps : a_a.vs;
			const auto& b = stage ? a_b.ps : a_b.vs;
			for (std::uint32_t v = 0; v < layout.count; ++v)
				if (((read >> v) & 1) && std::memcmp(&a.floats[layout.offset[v]], &b.floats[layout.offset[v]], layout.size[v] * sizeof(float)) != 0)
					return false;
		}
		return true;
	}

	namespace
	{
		/** @brief Each frame lighting component's float in a PS PerGeometry block and its FrameLighting index. */
		template <class F>
		void ForEachFrameLightingFloat(F&& a_f)
		{
			const auto& layout = LightingPSLayout();
			std::uint32_t row = 0;
			for (std::uint32_t i = 0; i < 4; ++i) {
				const std::uint32_t v = kPSFrameGeometry[i];
				for (std::uint32_t c = 0; c < layout.size[v] && row * 4 + c < kFrameLightingRows * 4; ++c)
					a_f(v, c, layout.offset[v] + c, row * 4 + c);
				row += (layout.size[v] + 3) / 4;
			}
		}
	}

	void MergeFrameLighting(const ConstantBlock& a_ps, FrameLighting& a_out, std::uint32_t& a_written)
	{
		static_assert(kFrameLightingRows * 4 <= 32);
		ForEachFrameLightingFloat([&](std::uint32_t, std::uint32_t, std::uint32_t a_float, std::uint32_t a_index) {
			if (!((a_written >> a_index) & 1) && a_ps.Written(a_float)) {
				a_out[a_index] = a_ps.floats[a_float];
				a_written |= 1u << a_index;
			}
		});
	}

	namespace
	{
		/** @brief Each fog float's stage, block float and FrameFog index. FogColor has none. */
		template <class F>
		void ForEachFogFloat(F&& a_visit)
		{
			const auto& vs = LightingVSLayout();
			for (std::uint32_t row = 0; row < kFrameFogRows; ++row)
				for (std::uint32_t c = 0; c < 4 && c < vs.size[kVSFrameFog[row]]; ++c)
					a_visit(false, vs.offset[kVSFrameFog[row]] + c, row * 4 + c);
			const auto& ps = LightingPSLayout();
			for (std::uint32_t c = 0; c < 4 && c < ps.size[kPSFogColor]; ++c)
				a_visit(true, ps.offset[kPSFogColor] + c, ~0u);
		}
	}

	void MergeFrameFog(const TechniqueConstants& a_technique, FrameFog& a_out, std::uint32_t& a_written)
	{
		static_assert(std::tuple_size_v<FrameFog> <= 32);
		ForEachFogFloat([&](bool a_pixel, std::uint32_t a_float, std::uint32_t a_index) {
			if (a_pixel)
				return;
			if (!((a_written >> a_index) & 1) && a_technique.vs.Written(a_float)) {
				a_out[a_index] = a_technique.vs.floats[a_float];
				a_written |= 1u << a_index;
			}
		});
	}

	void KeepTechniqueFog(const TechniqueConstants& a_from, TechniqueConstants& a_to)
	{
		ForEachFogFloat([&](bool a_pixel, std::uint32_t a_float, std::uint32_t) {
			(a_pixel ? a_to.ps : a_to.vs).floats[a_float] = (a_pixel ? a_from.ps : a_from.vs).floats[a_float];
		});
	}

	const float* ExtraRowsOf(const SceneTables& a_tables, std::uint32_t a_objectIndex)
	{
		if (a_objectIndex >= a_tables.extraOffset.size())
			return nullptr;
		const std::uint32_t offset = a_tables.extraOffset[a_objectIndex];
		if (offset == kNoExtraRows || std::size_t(offset + kExtraRows) * 4 > a_tables.extraRows.size())
			return nullptr;
		return &a_tables.extraRows[std::size_t(offset) * 4];
	}

	void CaptureExtrasInputs(std::array<float, 2>& a_landBlend, std::array<float, 4>& a_projectedGlobals)
	{
		// Shader timer 0 and the grid centres, read from engine globals.
		CS_ENGINE_READ_MARK(ShaderManagerState, CapturePoint);
		auto at = [](std::uintptr_t a_offset) { return *reinterpret_cast<const float*>(REL::Offset(a_offset).address()); };
		// SetupGeometry for techniques 8 and 19 blends two BSShaderManager::State positions by its clock. Each runtime's own arithmetic, to match bits:
		// AE multiplies by 0.2 (0x141ad2840) over the fade seconds, SE (FUN_1412f4e20) divides by fade seconds times 5.
		const float elapsed = at(kStateTimer) - at(kStateGridLerpStart);
		float t = REL::Module::IsSE() ? elapsed / (at(kStateLandFadeSeconds) * 5.0f) : elapsed * (at(kLandFadeFraction) / at(kStateLandFadeSeconds));
		t = t <= 0.0f ? 0.0f : 1.0f <= t ? 1.0f : t;
		a_landBlend[0] = (at(kStateGridCenterX) - at(kStateOldGridCenterX)) * t + at(kStateOldGridCenterX);
		a_landBlend[1] = (at(kStateGridCenterY) - at(kStateOldGridCenterY)) * t + at(kStateOldGridCenterY);
		// The pixel parameters' globals from FUN_1414e00c0: the two tilings and the projected-normals switch.
		a_projectedGlobals[0] = at(Engine::Address::kProjectedTiling);
		a_projectedGlobals[1] = at(Engine::Address::kProjectedTiling2);
		a_projectedGlobals[2] = 0.0f;
		a_projectedGlobals[3] = *reinterpret_cast<const std::uint8_t*>(REL::Offset(Engine::Address::kProjectedNormals).address()) ? 1.0f : 0.0f;
	}

	ExtrasFrame SampleExtrasFrame()
	{
		ExtrasFrame frame;
		const auto& globals = FrameGlobals::Current();
		frame.landBlend[0] = globals.landBlend[0];
		frame.landBlend[1] = globals.landBlend[1];
		std::memcpy(frame.projectedGlobals, globals.projectedGlobals.data(), sizeof(frame.projectedGlobals));
		// The ProjectedUV projection: a fixed rotation about Z at posAdjust, built by the engine's own NiTransform-to-matrix routine.
		using ToMatrix = void (*)(float*, const RE::NiTransform*);
		static const REL::Relocation<ToMatrix> toMatrix{ REL::Offset(Engine::Address::kTransformToMatrix) };
		RE::NiTransform projection;
		projection.rotate.entry[0][0] = 0.0f;
		projection.rotate.entry[0][1] = 1.0f;
		projection.rotate.entry[0][2] = 0.0f;
		projection.rotate.entry[1][0] = -1.0f;
		projection.rotate.entry[1][1] = 0.0f;
		projection.rotate.entry[1][2] = 0.0f;
		projection.rotate.entry[2][0] = 0.0f;
		projection.rotate.entry[2][1] = 0.0f;
		projection.rotate.entry[2][2] = 1.0f;
		// Native: the frame camera's eye (the posAdjust SetCameraData gives the main camera). Guest: the shadow state's.
		if (Snapshot::FrameCamera::Owned()) {
			const auto& eye = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
			projection.translate = { eye.x, eye.y, eye.z };
		} else
			projection.translate = CS_ENGINE_READ(ShadowState, CapturePoint, globals::game::shadowState)->GetRuntimeData().posAdjust.getEye();
		projection.scale = 1.0f;
		toMatrix(frame.projection, &projection);
		return frame;
	}

	void CompleteExtras(const float* a_static, std::uint32_t a_objectFlags, const float (&a_world)[12], const ExtrasFrame& a_frame, float* a_out)
	{
		std::memcpy(a_out, a_static, sizeof(float) * kExtraRows * 4);
		if (a_objectFlags & kObjectLandBlend) {
			float* land = a_out + kExtraRowLandBlend * 4;
			land[2] = a_frame.landBlend[0] - a_world[3];
			land[3] = a_frame.landBlend[1] - a_world[7];
		}
		if (!(a_objectFlags & kObjectProjectedUV))
			return;
		const float mode = a_static[kExtraRowLandBlend * 4];
		float* proj = a_out + kExtraRowTextureProj * 4;
		if (mode != kTextureProjShape) {
			// m = W x P, with W the placement as a row-vector matrix. TextureProj's rows are m's columns.
			const float* p = a_frame.projection;
			float w[16]{};
			for (int i = 0; i < 3; ++i) {
				for (int k = 0; k < 3; ++k)
					w[i * 4 + k] = a_world[k * 4 + i];
				w[12 + i] = a_world[i * 4 + 3];
			}
			w[15] = 1.0f;
			float m[16];
			if (mode == kTextureProjProjection) {
				std::memcpy(m, p, sizeof(m));
			} else {
				for (int i = 0; i < 4; ++i)
					for (int j = 0; j < 4; ++j)
						m[i * 4 + j] = w[i * 4 + 0] * p[0 * 4 + j] + w[i * 4 + 1] * p[1 * 4 + j] + w[i * 4 + 2] * p[2 * 4 + j] + w[i * 4 + 3] * p[3 * 4 + j];
			}
			for (int r = 0; r < 3; ++r)
				for (int i = 0; i < 4; ++i)
					proj[r * 4 + i] = m[i * 4 + r];
		}
		std::memcpy(a_out + (kExtraRowProjectedParams + 2) * 4, a_frame.projectedGlobals, sizeof(a_frame.projectedGlobals));
	}

	GeometryConstants ObjectGeometryConstants(const SceneTables& a_tables, const FrameTables& a_frame, std::uint32_t a_objectIndex, const BindlessPlacement& a_placement,
		const BindlessShading& a_shading, const ExtrasFrame& a_extrasFrame, const RE::NiPoint3& a_eye, const RE::NiPoint3& a_previousEye)
	{
		const auto& object = a_tables.objects[a_objectIndex];
		GeometryConstants constants = a_frame.geometryConstants[object.pipelineIndex];
		const auto& vsLayout = LightingVSLayout();
		const auto& psLayout = LightingPSLayout();
		// The placement row's transforms. Render flag 0x10 is already applied, so previous equals current.
		StoreRelative(&constants.vs.floats[vsLayout.offset[kVSWorld]], a_placement.world, a_eye);
		StoreRelative(&constants.vs.floats[vsLayout.offset[kVSPreviousWorld]], a_placement.previousWorld, a_previousEye);
		// Components SetupGeometry does not write for this pass keep the unwritten sentinel, as the engine's do.
		ObjectShading shading = a_shading.shading;
		auto* const shadingFloats = reinterpret_cast<float*>(&shading);
		for (std::uint32_t i = 0; i < sizeof(ObjectShading) / sizeof(float); ++i)
			if (!(a_shading.written & (1u << i)))
				shadingFloats[i] = std::bit_cast<float>(kUnwrittenBits);
		std::memcpy(&constants.ps.floats[psLayout.offset[kPSMaterialData]], shading.materialData, sizeof(shading.materialData));
		std::memcpy(&constants.ps.floats[psLayout.offset[kPSEmitColor]], shading.emitColor, sizeof(shading.emitColor));
		constants.ps.floats[psLayout.offset[kPSSSRParams] + 3] = shading.ssrSpecular;
		// The feature block's variables for objects that use them, instead of the pipeline template's.
		const auto& block = Extensions::ShadingBlockRule();
		if (object.flags & block.objectFlags)
			for (const auto& variable : block.variables)
				std::memcpy(&constants.vs.floats[vsLayout.offset[variable.variable]], a_shading.featureBlock + variable.firstWord, variable.floats * sizeof(float));
		// The extras rows as the draw completes them. The engine never writes ProjectedUVParams.y, so it keeps the unwritten sentinel.
		float completed[kExtraRows * 4];
		if (const float* staticRows = ExtraRowsOf(a_tables, a_objectIndex)) {
			CompleteExtras(staticRows, object.flags, a_placement.world, a_extrasFrame, completed);
			const float* rows = completed;
			if (object.flags & kObjectLandBlend)
				std::memcpy(&constants.vs.floats[vsLayout.offset[kVSLandBlendParams]], rows + kExtraRowLandBlend * 4, 4 * sizeof(float));
			if (object.flags & kObjectProjectedUV) {
				std::memcpy(&constants.vs.floats[vsLayout.offset[kVSTextureProj]], rows + kExtraRowTextureProj * 4, 12 * sizeof(float));
				const float* params = rows + kExtraRowProjectedParams * 4;
				float* out = &constants.ps.floats[psLayout.offset[kPSProjectedUVParams]];
				out[0] = params[0];
				out[2] = params[2];
				out[3] = params[3];
				std::memcpy(&constants.ps.floats[psLayout.offset[kPSProjectedUVParams + 1]], params + 4, 4 * sizeof(float));
				std::memcpy(&constants.ps.floats[psLayout.offset[kPSProjectedUVParams + 2]], params + 8, 4 * sizeof(float));
			}
		}
		return constants;
	}

	GeometryPatchOffsets GeometryPatchOffsetsOf(std::span<const std::uint8_t> a_vsTable, std::span<const std::uint8_t> a_psTable)
	{
		const auto& vsLayout = LightingVSLayout();
		const auto& psLayout = LightingPSLayout();
		GeometryPatchOffsets offsets;
		offsets.vsWorld = OffsetOf(a_vsTable, kVSWorld, kVSFirstVariable[kPerGeometry]);
		offsets.vsWorldSize = vsLayout.size[kVSWorld];
		offsets.vsPreviousWorld = OffsetOf(a_vsTable, kVSPreviousWorld, kVSFirstVariable[kPerGeometry]);
		offsets.vsPreviousWorldSize = vsLayout.size[kVSPreviousWorld];
		offsets.psMaterialData = OffsetOf(a_psTable, kPSMaterialData, kPSFirstVariable[kPerGeometry]);
		offsets.psMaterialDataSize = psLayout.size[kPSMaterialData];
		offsets.psEmitColor = OffsetOf(a_psTable, kPSEmitColor, kPSFirstVariable[kPerGeometry]);
		offsets.psEmitColorSize = psLayout.size[kPSEmitColor];
		offsets.psSSRParams = OffsetOf(a_psTable, kPSSSRParams, kPSFirstVariable[kPerGeometry]);
		offsets.psSSRParamsSize = psLayout.size[kPSSSRParams];
		const auto& block = Extensions::ShadingBlockRule();
		for (std::size_t i = 0; i < block.variables.size(); ++i) {
			offsets.vsBlock[i] = OffsetOf(a_vsTable, block.variables[i].variable, kVSFirstVariable[kPerGeometry]);
			offsets.vsBlockSize[i] = vsLayout.size[block.variables[i].variable];
		}
		offsets.vsLandBlendParams = OffsetOf(a_vsTable, kVSLandBlendParams, kVSFirstVariable[kPerGeometry]);
		offsets.vsLandBlendParamsSize = vsLayout.size[kVSLandBlendParams];
		offsets.vsTextureProj = OffsetOf(a_vsTable, kVSTextureProj, kVSFirstVariable[kPerGeometry]);
		offsets.vsTextureProjSize = vsLayout.size[kVSTextureProj];
		for (std::uint32_t i = 0; i < 3; ++i) {
			offsets.psProjectedUVParams[i] = OffsetOf(a_psTable, kPSProjectedUVParams + i, kPSFirstVariable[kPerGeometry]);
			offsets.psProjectedUVParamsSize[i] = psLayout.size[kPSProjectedUVParams + i];
		}
		return offsets;
	}

	void PatchObjectGeometry(const SceneTables& a_tables, std::uint32_t a_objectIndex, const BindlessPlacement& a_placement,
		const BindlessShading& a_shading, const RE::NiPoint3& a_eye, const RE::NiPoint3& a_previousEye, const GeometryPatchOffsets& a_offsets,
		std::span<std::byte> a_vsOut, std::span<std::byte> a_psOut)
	{
		const auto& object = a_tables.objects[a_objectIndex];
		const auto& shading = a_shading.shading;

		// Writes a_count floats at a float offset, clipped to the group. Unwritten components, the quiet NaN sentinel, become zero as in PackConstantGroup.
		auto write = [](std::span<std::byte> a_out, std::uint32_t a_offset, std::uint32_t a_count, const float* a_values, std::uint32_t a_available) {
			if (a_offset == ~0u)
				return;
			for (std::uint32_t c = 0; c < a_count; ++c) {
				const std::size_t at = (std::size_t(a_offset) + c) * 4;
				if (at + 4 > a_out.size())
					return;
				float value = c < a_available ? a_values[c] : 0.0f;
				if (std::bit_cast<std::uint32_t>(value) == kUnwrittenBits)
					value = 0.0f;
				std::memcpy(a_out.data() + at, &value, 4);
			}
		};

		float world[16] = {};
		StoreRelative(world, a_placement.world, a_eye);
		write(a_vsOut, a_offsets.vsWorld, a_offsets.vsWorldSize, world, 12);
		StoreRelative(world, a_placement.previousWorld, a_previousEye);
		write(a_vsOut, a_offsets.vsPreviousWorld, a_offsets.vsPreviousWorldSize, world, 12);

		write(a_psOut, a_offsets.psMaterialData, a_offsets.psMaterialDataSize, shading.materialData,
			static_cast<std::uint32_t>(std::size(shading.materialData)));
		write(a_psOut, a_offsets.psEmitColor, a_offsets.psEmitColorSize, shading.emitColor,
			static_cast<std::uint32_t>(std::size(shading.emitColor)));
		const auto& block = Extensions::ShadingBlockRule();
		if (object.flags & block.objectFlags)
			for (std::size_t i = 0; i < block.variables.size(); ++i)
				write(a_vsOut, a_offsets.vsBlock[i], a_offsets.vsBlockSize[i], a_shading.featureBlock + block.variables[i].firstWord, block.variables[i].floats);
		if (const float* rows = ExtraRowsOf(a_tables, a_objectIndex)) {
			if (object.flags & kObjectLandBlend)
				write(a_vsOut, a_offsets.vsLandBlendParams, a_offsets.vsLandBlendParamsSize, rows + kExtraRowLandBlend * 4, 4);
			if (object.flags & kObjectProjectedUV) {
				write(a_vsOut, a_offsets.vsTextureProj, a_offsets.vsTextureProjSize, rows + kExtraRowTextureProj * 4, 12);
				const float* params = rows + kExtraRowProjectedParams * 4;
				// x, then z and w. The engine never writes y, so the template's zero stays.
				if (a_offsets.psProjectedUVParams[0] != ~0u) {
					write(a_psOut, a_offsets.psProjectedUVParams[0], 1, params, 1);
					if (a_offsets.psProjectedUVParamsSize[0] >= 4)
						write(a_psOut, a_offsets.psProjectedUVParams[0] + 2, 2, params + 2, 2);
				}
				write(a_psOut, a_offsets.psProjectedUVParams[1], a_offsets.psProjectedUVParamsSize[1], params + 4, 4);
				write(a_psOut, a_offsets.psProjectedUVParams[2], a_offsets.psProjectedUVParamsSize[2], params + 8, 4);
			}
		}
		// Only SSRParams.w is per object. The rest stays as the template packed it.
		if (a_offsets.psSSRParams != ~0u && a_offsets.psSSRParamsSize > 3) {
			const std::size_t at = (std::size_t(a_offsets.psSSRParams) + 3) * 4;
			if (at + 4 <= a_psOut.size()) {
				float value = shading.ssrSpecular;
				if (std::bit_cast<std::uint32_t>(value) == kUnwrittenBits)
					value = 0.0f;
				std::memcpy(a_psOut.data() + at, &value, 4);
			}
		}
	}

	void StoreRelativeTo(float* a_out, const float (&a_world)[12], const RE::NiPoint3& a_eye)
	{
		StoreRelative(a_out, a_world, a_eye);
	}

	void BuildObjectRecord(const SceneTables& a_tables, std::uint32_t a_objectIndex, std::uint32_t a_renderFlags, BindlessObject& a_out)
	{
		const auto& object = a_tables.objects[a_objectIndex];
		a_out.ancestorValue = a_tables.ancestorValue[a_objectIndex].value;
		// The fade root reference in bits 9-31 comes from the root states' family, ORed in with the families' words below.
		a_out.recordFlags = RecordFlagsOf(object.flags, kNoFadeRoot);
		// The native AlphaTestRefBuffer value: threshold / 255, or 0 when not alpha tested since the test is then compiled out.
		// A Blood effect uses its threshold whatever its alpha test.
		a_out.alphaTestRef = AlphaTestRefOf(object.flags, object.pipelineIndex < a_tables.pipelines.size() ? &a_tables.pipelines[object.pipelineIndex] : nullptr);
		// The feature block is zero apart from the family's record word below.
		std::fill(std::begin(a_out.featureBlock), std::end(a_out.featureBlock), 0u);
		// The table families' references, ORed into their record words, such as TreeWind's tree slot and generation, which is never 0.
		for (const auto& family : a_tables.families.All())
			family.WriteRecordWords(reinterpret_cast<std::uint32_t*>(&a_out), a_objectIndex);
		// Skinning: the palette block's rows.
		const bool skinned = (object.flags & kObjectPaletteBlock) && a_objectIndex < a_tables.boneOffset.size();
		const auto palette = skinned ? PaletteRowsOf(a_tables.boneOffset[a_objectIndex], a_tables.boneRows[a_objectIndex]) : PaletteRows{};
		a_out.boneOffset = palette.current;
		a_out.previousBoneOffset = palette.previous;
		a_out.boneRows = skinned ? a_tables.boneRows[a_objectIndex] : 0u;
		const bool extras = a_objectIndex < a_tables.extraOffset.size() && a_tables.extraOffset[a_objectIndex] != kNoExtraRows;
		a_out.extraOffset = extras ? a_tables.extraOffset[a_objectIndex] : 0u;
		// The LOD fades the pass draws with, which the draw fades while the object's fade node has them apply.
		std::uint32_t fades = 0;
		if (!(object.flags & kObjectNoBindings) && object.pipelineIndex < a_tables.pipelines.size()) {
			const std::uint32_t pass = a_tables.pipelines[object.pipelineIndex].passDescriptor;
			fades = ((pass & 0x200u) ? kLodFadeSpecular | ((a_renderFlags & 2) ? 0u : kLodFadeSsr) : 0u) | (((pass >> 24) & 0x3f) == 1 ? kLodFadeEnvmap : 0u);
		}
		a_out.lodFades = fades;
		// Refraction variant bits from the key, the program family's bits, and a decal's nudge.
		if (!(object.flags & kObjectNoBindings) && object.pipelineIndex < a_tables.pipelines.size()) {
			const auto& key = a_tables.pipelines[object.pipelineIndex];
			a_out.recordFlags |= RefractionRecordFlagsOf(key) | FamilyRecordFlagsOf(key, object.flags) | DecalRecordFlagsOf(key);
		}
	}

	namespace
	{
		thread_local const ControlledShading* t_controlled = nullptr;
	}

	ControlledShading ReadControlledShading(const RE::BSShaderProperty& a_property, bool a_effect)
	{
		ControlledShading out;
		out.material = a_property.material;
		out.effect = a_effect;
		const RE::NiColor* colour = nullptr;
		if (a_effect) {
			const auto& effect = static_cast<const RE::BSEffectShaderProperty&>(a_property);
			colour = effect.emittanceColor;
			if (const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(effect.material))
				out.materialAlpha = material->baseColor.alpha;
		} else {
			const auto& lighting = static_cast<const RE::BSLightingShaderProperty&>(a_property);
			colour = lighting.emissiveColor;
			out.emissiveMult = lighting.emissiveMult;
			if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(lighting.material))
				out.materialAlpha = material->materialAlpha;
		}
		if (colour) {
			out.hasEmissive = true;
			out.emissive[0] = colour->red;
			out.emissive[1] = colour->green;
			out.emissive[2] = colour->blue;
		}
		return out;
	}

	ControlledShadingScope::ControlledShadingScope(const ControlledShading* a_values) :
		previous(std::exchange(t_controlled, a_values))
	{}

	ControlledShadingScope::~ControlledShadingScope()
	{
		t_controlled = previous;
	}

	const ControlledShading* ControlledShadingFor(const RE::BSShaderProperty& a_property)
	{
		return t_controlled && t_controlled->material == a_property.material ? t_controlled : nullptr;
	}

	namespace
	{
		void ReadEffectInputs(const RE::BSEffectShaderProperty& a_property, LightingShadingInputs& a_in)
		{
			if (const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(a_property.material)) {  // lifetime-ok: the property holds it
				a_in.hasMaterial = true;
				a_in.materialAlpha = material->baseColor.alpha;
			}
			// FUN_141480fc0 re-points emittanceColor as it does a Lighting property's emissiveColor.
			if (const auto* colour = a_property.emittanceColor) {
				a_in.hasEmissive = true;
				a_in.emissiveKey = colour;
				a_in.emissive[0] = colour->red;
				a_in.emissive[1] = colour->green;
				a_in.emissive[2] = colour->blue;
			}
		}

		void ReadLightingInputs(const RE::BSLightingShaderProperty& a_property, LightingShadingInputs& a_in)
		{
			auto& in = a_in;
			in.envmapLODFade = a_property.envmapLODFade;
			in.specularLODFade = a_property.specularLODFade;
			in.emissiveMult = a_property.emissiveMult;
			if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property.material)) {
				in.hasMaterial = true;
				in.materialAlpha = material->materialAlpha;
				in.refractionPower = material->refractionPower;
			}
			if (const auto* colour = a_property.emissiveColor) {
				in.hasEmissive = true;
				in.emissiveKey = colour;
				in.emissive[0] = colour->red;
				in.emissive[1] = colour->green;
				in.emissive[2] = colour->blue;
			}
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

	void SampleShading(const RE::BSGeometry* a_geometry, const RE::BSShaderProperty& a_base, std::uint32_t a_pass, bool a_member, BindlessShading& a_out)
	{
		// A material port's property gets the port's shading row.
		if (const std::uint8_t port = Extensions::PortOfRtti(a_base.GetRTTI())) {
			Extensions::SamplePortShading(port, a_base, a_pass, a_member, a_out);
			return;
		}
		const auto& property = static_cast<const RE::BSLightingShaderProperty&>(a_base);
		auto inputs = ReadShadingInputs(property);
		// Free: the controllers' inputs come from the published record (ControlledShadingScope).
		if (const auto* controlled = ControlledShadingFor(property)) {
			inputs.materialAlpha = controlled->materialAlpha;
			inputs.emissiveMult = controlled->emissiveMult;
		}
		SampleShadingFrom(inputs, property, a_geometry ? Engine::Lifetime::FadeNodeOf(*a_geometry, &property) : nullptr, a_pass, a_member, a_out);
	}

	void SampleShadingFrom(const LightingShadingInputs& a_inputs, const RE::BSShaderProperty& a_property, const RE::BSFadeNode* a_fadeNode,
		std::uint32_t a_pass, bool a_member, BindlessShading& a_out)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		// Which components SetupGeometry writes depends on the pass.
		const bool specular = (a_pass & 0x200u) != 0;  // the pass descriptor's Specular bit
		// MaterialData.x is envmapLODFade at property +0x104, written for Envmap, MultilayerParallax and Eye (1414dd040).
		const std::uint32_t technique = (a_pass >> 24) & 0x3f;
		const bool envmap = technique == 1 || technique == 0xb || technique == 0x10;
		auto& shading = a_out.shading;
		// Refraction has no Lighting pass, but its draw reads MaterialData.x, the refraction LOD fade GetRenderPasses leaves at +0x104,
		// and MaterialData.w, the material's refractionPower. Neither is in written, since no engine Lighting constant compares with them.
		const bool refraction = (a_inputs.flags & (static_cast<std::uint64_t>(Flag::kRefraction) | static_cast<std::uint64_t>(Flag::kTempRefraction))) != 0;
		shading.materialData[0] = (envmap || refraction) ? a_inputs.envmapLODFade : 0.0f;
		shading.materialData[1] = specular ? a_inputs.specularLODFade : 0.0f;
		// GetRenderPasses leaves materialAlpha times the fade node's currentFade, for whichever camera called it last.
		// A member uses the material's alone, because the draw multiplies its root's fade in.
		shading.materialData[2] = a_member && a_inputs.hasMaterial ? a_inputs.materialAlpha : a_inputs.alpha;
		shading.materialData[3] = refraction && a_inputs.hasMaterial ? a_inputs.refractionPower : 0.0f;
		const bool hasEmissive = a_inputs.hasEmissive;
		a_out.written = (envmap ? 1u : 0u) | (specular ? 2u : 0u) | 4u | (hasEmissive ? 0x70u : 0u) | 0x80u;
		float mult = a_inputs.emissiveMult;
		for (std::size_t c = 0; c < 3; ++c)
			shading.emitColor[c] = hasEmissive ? a_inputs.emissive[c] : 0.0f;
		// Linear Lighting's LightingGeometryUpload: the colour in the working space, times its emissive multiplier too.
		if (const auto* space = Integrations::LinearLighting::LiveWorkingSpace(); space && hasEmissive) {
			Integrations::LinearLighting::ToWorking(*space, shading.emitColor);
			mult *= globals::features::linearLighting.settings.emitColorMult;
		}
		for (float& c : shading.emitColor)
			c *= mult;
		shading.ssrSpecular = ((GeometryPort::kMainPassRenderFlags & 2) ? 0.0f : 1.0f) * (specular ? a_inputs.specularLODFade : 0.0f);
		a_out.padding = 0u;
		// The feature block as its contribution derives it now. The rest is zero.
		float block[Api::kShadingBlockWords]{};
		Extensions::DeriveShading(a_property, a_inputs.flags, a_fadeNode, block);
		const std::uint32_t words = Extensions::ShadingBlockRule().blockWords;
		std::memcpy(a_out.featureBlock, block, words * sizeof(float));
		std::fill(std::begin(a_out.featureBlock) + words, std::end(a_out.featureBlock), 0.0f);
	}

	std::uint32_t PackedPositionOf(const StageLayout& a_layout, std::span<const std::uint8_t> a_table, std::uint64_t a_variables, std::uint32_t a_firstVariable,
		std::uint32_t a_float)
	{
		for (std::uint32_t i = 0; i < a_layout.count; ++i) {
			const std::uint32_t first = a_layout.offset[i];
			const std::uint32_t end = first + a_layout.size[i];
			if (!((a_variables >> i) & 1) || a_float < first || a_float >= end)
				continue;
			const auto offset = OffsetOf(a_table, i, a_firstVariable);
			return offset == ~0u ? ~0u : offset + (a_float - first);
		}
		return ~0u;
	}

	std::size_t ConstantGroupSize(const StageLayout& a_layout, std::span<const std::uint8_t> a_table, std::uint64_t a_variables, std::uint32_t a_firstVariable)
	{
		std::size_t end = 0;
		for (std::uint32_t i = 0; i < a_layout.count; ++i) {
			if (!((a_variables >> i) & 1))
				continue;
			if (const auto offset = OffsetOf(a_table, i, a_firstVariable); offset != ~0u)
				end = std::max<std::size_t>(end, (offset + a_layout.size[i]) * 4);
		}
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
			if (!((a_variables >> i) & 1))
				continue;
			const auto offset = OffsetOf(a_table, i, a_firstVariable);
			if (offset == ~0u)
				continue;
			for (std::uint32_t c = 0; c < a_layout.size[i]; ++c) {
				if (a_block.Written(a_layout.offset[i] + c))
					std::memcpy(a_out.data() + (offset + c) * 4, &a_block.floats[a_layout.offset[i] + c], 4);
			}
		}
		return size;
	}
}
