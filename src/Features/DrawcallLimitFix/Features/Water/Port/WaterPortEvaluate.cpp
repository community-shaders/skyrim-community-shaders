// The water port's pure functions. SE 1.5.97 and AE 1.6.1170 compute the same. Each value is computed in the engine's operation order, so
// the results match bit for bit.

#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "Utils/Game.h"

#include <DirectXMath.h>

#include <algorithm>
#include <bit>
#include <cstring>

#pragma float_control(precise, on, push)
#pragma STDC FP_CONTRACT OFF

namespace DCLF::Features::Water::Port
{
	namespace
	{
		using namespace DirectX;

		// The bits State::ModifyShaderLookup drops.
		static_assert(kRuntimeBits == (static_cast<std::uint32_t>(SIE::ShaderCache::WaterShaderFlags::Reflections) |
										  static_cast<std::uint32_t>(SIE::ShaderCache::WaterShaderFlags::Cubemap) |
										  static_cast<std::uint32_t>(SIE::ShaderCache::WaterShaderFlags::Interior)));

		constexpr std::size_t kShallowColor = 0x60;  // rgb and sun sparkle power
		constexpr std::size_t kDeepColor = 0x70;
		constexpr std::size_t kReflectionColor = 0x80;
		constexpr std::size_t kVarAmounts = 0x90;  // sun specular power, reflection amount, alpha, refraction magnitude
		constexpr std::size_t kBlendRadiusZ = 0xA8;
		constexpr std::size_t kSpecularPower = 0xC8;
		constexpr std::size_t kSpecularRadius = 0xCC;  // FresnelRI.w is max(it * 0.1, 1)
		constexpr std::size_t kWaterParams = 0xE0;     // noise falloff, reflection magnitude, sun sparkle magnitude, +0xEC
		constexpr std::size_t kDepthProperties = 0xF0;
		constexpr std::size_t kUvScale = 0x120;
		constexpr std::size_t kAmplitude = 0x130;
		constexpr std::size_t kBlendRadiusXY = 0x150;  // +0x150 and flowmap scale +0x154
		constexpr std::size_t kFogDistance = 0x158;    // above water fog distance far and +0x15C
		constexpr std::size_t kFogAmount = 0x160;
		constexpr std::size_t kFresnelAmount = 0x170;

		// SE 229957, 305338 and 229662; the same values on AE.
		constexpr float kSpecularRadiusScale = std::bit_cast<float>(0x3DCCCCCDu);  // 0.1
		// x and y halved and offset by a half, as rows.
		const XMFLOAT4X4 kTextureSpace{ 0.5f, 0.0f, 0.0f, 0.5f, 0.0f, 0.5f, 0.0f, 0.5f, 0.0f, 0.0f, 0.5f, 0.5f, 0.0f, 0.0f, 0.0f, 1.0f };

		float ReadFloat(MaterialBytes a_bytes, std::size_t a_offset)
		{
			float value = 0.0f;
			std::memcpy(&value, a_bytes.data() + a_offset, sizeof(value));
			return value;
		}

		Row Copy(MaterialBytes a_bytes, std::size_t a_offset)
		{
			Row row;
			std::memcpy(row.data(), a_bytes.data() + a_offset, sizeof(row));
			return row;
		}

		/** @brief The object's matrix in rows (SE 99814, AE 106462): scaled rotation and translation less a_posAdjust. */
		XMFLOAT4X4 ObjectMatrix(const RE::NiTransform& a_world, const std::array<float, 3>& a_posAdjust)
		{
			const auto& r = a_world.rotate.entry;
			const float s = a_world.scale;
			const auto& t = a_world.translate;
			return {
				s * r[0][0], s * r[1][0], s * r[2][0], 0.0f,
				s * r[0][1], s * r[1][1], s * r[2][1], 0.0f,
				s * r[0][2], s * r[1][2], s * r[2][2], 0.0f,
				t.x - a_posAdjust[0], t.y - a_posAdjust[1], t.z - a_posAdjust[2], 1.0f
			};
		}

		std::array<Row, 4> Rows(const XMFLOAT4X4& a_matrix)
		{
			std::array<Row, 4> rows;
			for (std::uint32_t i = 0; i < 4; ++i)
				rows[i] = { a_matrix.m[i][0], a_matrix.m[i][1], a_matrix.m[i][2], a_matrix.m[i][3] };
			return rows;
		}

		XMFLOAT4X4 Store(FXMMATRIX a_matrix)
		{
			XMFLOAT4X4 out;
			XMStoreFloat4x4(&out, a_matrix);
			return out;
		}

		XMFLOAT4X4 LoadMatrix(const std::array<float, 16>& a_values)
		{
			XMFLOAT4X4 out;
			std::memcpy(&out, a_values.data(), sizeof(out));
			return out;
		}

		RE::NiColor ToWorking(const RE::NiColor& a_color) { return globals::features::linearLighting.SRGBToWorking(a_color); }
	}

	std::uint32_t RawDescriptor(std::uint32_t a_passEnum)
	{
		switch (a_passEnum) {
		case kSimplePass:
			return 0x5800;
		case kSimpleColorsPass:
			return 0x5801;
		case kMaskPass:
		case kWadingMaskPass:
			return 0x5000;
		case kMaskColorsPass:
		case kWadingMaskColorsPass:
			return 0x5001;
		default:
			return a_passEnum - kSurfacePassBase;
		}
	}

	MaterialBytes BytesOf(const RE::BSWaterShaderMaterial& a_material)
	{
		static_assert(sizeof(RE::BSWaterShaderMaterial) == kMaterialBytes);
		return MaterialBytes(reinterpret_cast<const std::byte*>(&a_material), kMaterialBytes);
	}

	TechniqueRows EvaluateTechnique(std::uint32_t a_descriptor, const FrameInputs& a_frame)
	{
		TechniqueRows rows;
		// The engine also tests descriptor & ~0x80, which is never zero with the Depth bit set.
		if (a_descriptor & Flag::kDepth)
			rows.vposOffset = { 1.0f / static_cast<float>(a_frame.renderWidth), 1.0f / static_cast<float>(a_frame.renderHeight), 0.0f, 0.0f };
		rows.posAdjust = { a_frame.posAdjust[0], a_frame.posAdjust[1], a_frame.posAdjust[2], a_frame.invFrameBufferRange };
		rows.qPosAdjust = rows.posAdjust;
		const float farPlane = a_frame.cameraFar, nearPlane = a_frame.cameraNear;
		rows.cameraData = { farPlane, nearPlane, farPlane - nearPlane, farPlane * nearPlane };
		rows.sunDir = a_frame.sunDir;
		rows.sunColor = a_frame.sunColor;
		return rows;
	}

	MaterialFrameRows EvaluateMaterialFrame(const FrameInputs& a_frame)
	{
		MaterialFrameRows out;
		// Without a fog property the distances are zero (FogParam.x is then 0 * inf, a NaN, as in the engine).
		const float fogNear = a_frame.hasFog ? a_frame.fogNear : 0.0f;
		const float fogFar = a_frame.hasFog ? a_frame.fogFar : 0.0f;
		const float inverseRange = 1.0f / (fogFar - fogNear);
		out.fog = { inverseRange * fogNear, inverseRange, a_frame.hasFog ? a_frame.fogPower : 0.0f, a_frame.hasFog ? a_frame.fogClamp : 0.0f };
		out.lighting = a_frame.waterLighting;
		if (a_frame.linearLighting) {
			const auto lighting = ToWorking(RE::NiColor{ out.lighting[0], out.lighting[1], out.lighting[2] });
			out.lighting = { lighting.red, lighting.green, lighting.blue, out.lighting[3] };
		}
		out.ssr = { a_frame.ssrEnabled ? a_frame.ssrIntensity : 0.0f, a_frame.ssrBlur, a_frame.ssrPerturbation, 0.0f };
		return out;
	}

	MaterialRow EvaluateMaterial(MaterialBytes a_material, const FrameInputs& a_frame)
	{
		MaterialRow out;
		auto& vs = out.vs;
		auto& ps = out.ps;
		const auto frame = EvaluateMaterialFrame(a_frame);
		const float power = frame.fog[2], clamp = frame.fog[3];

		vs[3] = Copy(a_material, kMaterialNormalScroll);
		vs[4] = Copy(a_material, kMaterialNormalScroll + 16);
		vs[5] = Copy(a_material, kUvScale);
		vs[0] = { frame.fog[0], frame.fog[1], ReadFloat(a_material, kFogDistance), ReadFloat(a_material, kFogDistance + 4) };
		vs[1] = { a_frame.fogNearColor[0], a_frame.fogNearColor[1], a_frame.fogNearColor[2], ReadFloat(a_material, kFogAmount) };
		vs[2] = { a_frame.fogFarColor[0], a_frame.fogFarColor[1], a_frame.fogFarColor[2], clamp };
		vs[5][3] = power;

		ps[12] = { frame.ssr[0], frame.ssr[1], 1.0f / static_cast<float>(a_frame.renderWidth), 1.0f / static_cast<float>(a_frame.renderHeight) };
		ps[13] = { frame.ssr[2], 0.0f, 0.0f, 0.0f };
		// w stays the engine's.
		const auto lit = [&](std::size_t a_offset) {
			Row colour = Copy(a_material, a_offset);
			if (a_frame.linearLighting) {
				const auto converted = ToWorking(RE::NiColor{ colour[0], colour[1], colour[2] });
				colour = { converted.red, converted.green, converted.blue, colour[3] };
			}
			for (std::size_t c = 0; c < colour.size(); ++c)
				colour[c] *= frame.lighting[c];
			return colour;
		};
		ps[0] = lit(kShallowColor);
		ps[1] = lit(kDeepColor);
		ps[2] = lit(kReflectionColor);
		ps[2][3] = a_frame.timer;
		float specularRadius = ReadFloat(a_material, kSpecularRadius) * kSpecularRadiusScale;
		if (specularRadius < 1.0f)
			specularRadius = 1.0f;
		ps[3] = { ReadFloat(a_material, kFresnelAmount), power, ReadFloat(a_material, kSpecularPower), specularRadius };
		ps[4] = { ReadFloat(a_material, kBlendRadiusXY), ReadFloat(a_material, kBlendRadiusXY + 4), ReadFloat(a_material, kBlendRadiusZ), 0.0f };
		ps[5] = Copy(a_material, kVarAmounts);
		ps[7] = Copy(a_material, kWaterParams);
		ps[7][3] = 1.0f / a_frame.invFrameBufferRange;
		ps[10] = vs[0];
		ps[8] = vs[1];
		ps[9] = vs[2];
		ps[11] = Copy(a_material, kDepthProperties);
		ps[6] = Copy(a_material, kAmplitude);
		return out;
	}

	ObjectRow EvaluateObject(const ObjectInputs& a_object, std::uint32_t a_descriptor, const FrameInputs& a_frame)
	{
		ObjectRow out;
		// Without a map every cell is the one cell of an empty one, and the shader finds no flow in it.
		const auto& flow = a_frame.flow;
		const auto width = static_cast<float>(std::max(flow.width, 1)), height = static_cast<float>(std::max(flow.height, 1));
		const auto offsetX = static_cast<float>(flow.offsetX), offsetY = static_cast<float>(flow.offsetY);
		if (a_object.waterFlags & kWaterFlagFlowmap)
			out.objectUV = { width, height, flow ? a_object.localScale : 1.0f, 0.0f };
		else if (a_object.waterFlags & kWaterFlagVertexColors)
			out.objectUV[0] = 1.0f;
		out.objectUV[3] = a_frame.unifiedWater ? 1.0f : 0.0f;

		if (a_descriptor & Flag::kWading) {
			const auto [x, y] = a_frame.displacementCell;
			if (a_descriptor & Flag::kFlowmap)
				out.cellTexCoordOffset = { x + offsetX, height - (y + offsetY), x, 1.0f - y };
		} else if (a_descriptor & Flag::kFlowmap) {
			std::int32_t cellX = 0, cellY = 0;
			Util::WorldToCell(a_object.world.translate, cellX, cellY);
			const auto x = static_cast<float>(cellX), y = static_cast<float>(cellY);
			out.cellTexCoordOffset = { x + offsetX, height - (y + offsetY) - 1.0f, x, -y };
		}
		return out;
	}

	GeometryRows EvaluateGeometry(const ObjectInputs& a_object, const FrameInputs& a_frame)
	{
		GeometryRows out;
		const auto object = ObjectMatrix(a_object.world, a_frame.posAdjust);
		const auto viewProj = LoadMatrix(a_frame.viewProj);
		const auto worldViewProj = Store(XMMatrixMultiplyTranspose(XMLoadFloat4x4(&object), XMLoadFloat4x4(&viewProj)));
		out.worldViewProj = Rows(worldViewProj);
		out.world = Rows(Store(XMMatrixTranspose(XMLoadFloat4x4(&object))));
		// The current world with the previous position adjust, not the object's previous world.
		const auto previous = ObjectMatrix(a_object.world, a_frame.previousPosAdjust);
		out.previousWorld = Rows(Store(XMMatrixTranspose(XMLoadFloat4x4(&previous))));
		// Stored as it is, because its columns are rows (SE 100609).
		out.textureProj = Rows(Store(XMMatrixMultiply(XMLoadFloat4x4(&kTextureSpace), XMLoadFloat4x4(&worldViewProj))));
		const auto& p = a_object.plane;
		const auto& eye = a_frame.eyePosition;
		out.reflectPlane = { p[0], p[1], p[2], (p[1] * eye[1] + eye[0] * p[0] + p[2] * eye[2]) - p[3] };
		out.projData = { a_frame.proj00, a_frame.proj11, 0.0f, 0.0f };
		return out;
	}

	Constants Assemble(const TechniqueRows& a_technique, const MaterialRow& a_material, const ObjectRow& a_object, const GeometryRows& a_geometry)
	{
		Constants out;
		out.vsTechnique = { a_technique.qPosAdjust };
		out.vsMaterial = a_material.vs;
		std::ranges::copy(a_geometry.world, out.vsGeometry.begin());
		std::ranges::copy(a_geometry.previousWorld, out.vsGeometry.begin() + 4);
		std::ranges::copy(a_geometry.worldViewProj, out.vsGeometry.begin() + 8);
		out.vsGeometry[12] = a_object.objectUV;
		out.vsGeometry[13] = a_object.cellTexCoordOffset;
		out.psTechnique = { a_technique.vposOffset, a_technique.posAdjust, a_technique.cameraData, a_technique.sunDir, a_technique.sunColor };
		out.psMaterial = a_material.ps;
		std::ranges::copy(a_geometry.textureProj, out.psGeometry.begin());
		out.psGeometry[4] = a_geometry.reflectPlane;
		out.psGeometry[5] = a_geometry.projData;
		return out;
	}

	RenderPasses DeriveRenderPasses(const ObjectInputs& a_object, std::uint32_t a_renderMode, const FrameInputs& a_frame)
	{
		return DeriveRenderPasses(PassShape{ .waterFlags = a_object.waterFlags, .vertexDescLow = a_object.vertexDescLow }, a_renderMode,
			PassFrame{ .cameraUnderwater = a_frame.cameraUnderwater,
				.interior = a_frame.interior,
				.waterEnabled = a_frame.waterEnabled,
				.localMapPasses = a_frame.localMapPasses });
	}
}

#pragma float_control(pop)
