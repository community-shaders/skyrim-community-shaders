// The native post chain's deferred families: the reflections pass (SE 100428 / AE 107146), RenderSSAO's two calls (100520 / 107245)
// and the water blend (100550 / 107285).
//
// Their containers are not called. CS reads the values the containers read, computes each step's rows from them and stages the steps
// of the world steps' build (WorldSteps.cpp). Then it writes back the engine state the containers leave behind.
//
// The globals are SE/AE pairs, matched in Ghidra by the order of their references in each SE/AE function pair.
// SE is untested at runtime.

#include "Globals.h"
#include "Features/Upscaling/LegacyRenderScale.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/Hooks.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WorldPass.h"
#include "EnginePorts/Skeleton/SkeletonSites.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace NativePost
	{
		namespace
		{
			// Code constants of the containers (AE .rdata, read in Ghidra; SE's have the same values).
			constexpr std::array<float, 3> kSsrPoint{ 0.0f, 0.0f, 1.0f };  // 0x1417ebc60: the point the ray march's row 1 takes to view space
			// 0x141aba790, 770, 780, 760: the mask downsample's four taps, in the order the reflections pass copies them.
			constexpr std::array<std::array<float, 4>, 4> kSsrMaskTaps{ { { -1.0f, -1.0f, 0.25f, 0.0f }, { -1.0f, 1.0f, 0.25f, 0.0f }, { 1.0f, -1.0f, 0.25f, 0.0f },
				{ 1.0f, 1.0f, 0.25f, 0.0f } } };
			constexpr std::uint32_t kSsrMaskGrid = 1024;          // the compute mask downsample's (width * 4 + 0x3FF) >> 10
			constexpr float kSaoAngle = 7.3145906e-10f;           // 0x141abd0b0: pi / 2^32, a random 32-bit number to an angle
			constexpr float kSaoProjection = -2.0f;               // 0x1417e5604
			constexpr float kSaoRadiusScale = 100.0f;             // 0x141ad2954
			constexpr float kSaoPowerExponent = 6.0f;             // 0x141ad28bc
			constexpr float kSaoDepthScale = 0.01f;               // 0x141ad2818
			constexpr float kSaoMinifyHalf = 0.5f;                // 0x141ad285c
			constexpr float kSunLength = 1.0e-6f;                 // 0x141ad27f8
			constexpr std::array<float, 4> kNoFogRange{ 5000000.0f, 0.1f, 1.0f, 0.0f };  // 0x141abbf40: fog with equal near and far
			constexpr float kSparkleNoiseDensity = -0.5f;         // 0x141ad2acc
			constexpr float kSsrCompositeScale = 0.8f;            // 0x141ad2868
			constexpr float kWaterMoveScale = 0.025f;             // 0x14189eac8

			/** @brief The reflections pass's and RenderSSAO's settings: the snapshot's. */
			WorldSettings WorldSettingsNow()
			{
				const auto* block = NativeBlock();
				return block ? block->world : WorldSettings{};
			}

			/** @brief A step of the RenderWorld scopes: explicit rows (the setters copy their struct as rows), zero. */
			NativeStep WorldStep(WorldScope a_scope, Effects::ImageSpaceEffectEnum a_effect, std::uint16_t a_variant, std::uint32_t a_rows)
			{
				NativeStep step{ .key = { a_scope, a_effect, a_variant }, .effect = EffectIndex(a_effect) };
				step.rows = ExplicitRows(a_rows);
				return step;
			}

			std::pair<float, float> TargetSize(std::int32_t a_target)
			{
				const auto& data = G().targets->GetRenderTargetProperties(a_target);
				return { static_cast<float>(data.width), static_cast<float>(data.height) };
			}

			/** @brief The dynamic-resolution ratios the engine's compute blur reads (1 when locked). */
			std::pair<float, float> BlurRatios()
			{
				const auto resolution = LegacyRenderScale::Addressing();
				return { resolution.Width(), resolution.Height() };
			}

			/**
			* @brief A compute shader's grid size, from its first macro as the engine's blur reads it (AE 0x1414d40b0: the shader's vfunc 0x68,
			* GRIDSIZE_X or GRIDSIZE_Y). Read once per shader.
			*/
			std::uint32_t GridSize(std::uintptr_t a_shader, std::string_view a_name)
			{
				static std::unordered_map<std::uintptr_t, std::uint32_t> s_sizes;
				if (const auto found = s_sizes.find(a_shader); found != s_sizes.end())
					return found->second;
				std::array<const char*, 8> macro{};
				using MacroFn = void (*)(std::uintptr_t, const char**);
				(*reinterpret_cast<MacroFn const* const*>(a_shader))[0x68 / 8](a_shader, macro.data());
				if (!macro[0] || !macro[1] || a_name != macro[0] || std::atoi(macro[1]) <= 0)
					RenderGraph::Fatal("ImageSpace", fmt::format("native post chain: a compute blur's first macro is not {}", a_name));
				return s_sizes[a_shader] = static_cast<std::uint32_t>(std::atoi(macro[1]));
			}

			/** @brief The reflections pass's inputs, read at its hook. */
			struct ReflectionInputs
			{
				std::uint16_t normals = 0;  // the normals parity (AE 0x1414d0490)
				std::int32_t divider = 0;   // 0 without the mask downsample
				bool blur = false;
				std::array<float, 4> ray{};
				std::array<float, 3> point{};  // kSsrPoint in the world camera's view space
				std::pair<float, float> main{}, mask{}, raw{}, blurred{};
				std::pair<float, float> ratios{ 1.0f, 1.0f };
				std::uint32_t gridX = 0, gridY = 0;
			};

			/** @brief Render owner, at the reflections pass's hook, after the camera data is set. */
			ReflectionInputs ReadReflections()
			{
				using T = RE::RENDER_TARGET;
				const auto s = WorldSettingsNow();
				ReflectionInputs in;
				in.normals = EngineNormalsParity();
				if (s.ssrDownsample && s.ssrDivider > 1)
					in.divider = s.ssrDivider;
				in.blur = s.ssrBlur;
				const float radius = s.ssrRay[0];
				in.ray = { radius, s.ssrRay[1], s.ssrRay[2], 1.0f / radius };
				// The ray march's row 1: the camera data's view matrix (+0x30, row vectors) applied to the point (AE 0x1414d54b0): the
				// drawn camera's view (the snapshot's camera placed by the presentation blend and turned by late look), built the same way as
				// SetCameraData's. The ray march takes this row as the water's up direction in view space and reads depth and projection from
				// the same drawn camera's frame block, so the snapshot's own view would tilt every reflection by late look's pitch.
				const std::array<float, 16> view = Snapshot::FrameCamera::View().view;
				for (std::uint32_t c = 0; c < 3; ++c)
					in.point[c] = kSsrPoint[1] * view[4 + c] + kSsrPoint[0] * view[c] + kSsrPoint[2] * view[8 + c] + view[12 + c];
				in.main = TargetSize(T::kMAIN);
				in.mask = TargetSize(T::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED);
				in.raw = TargetSize(T::kSSR_RAW);
				in.blurred = TargetSize(T::kSSR_BLURRED0);
				if (in.blur) {
					in.ratios = BlurRatios();
					const auto blur = Field<std::uintptr_t>(ManagerBase(), 0x188);
					in.gridX = GridSize(Field<std::uintptr_t>(blur, 0x10), "GRIDSIZE_X");
					in.gridY = GridSize(Field<std::uintptr_t>(blur, 0x18), "GRIDSIZE_Y");
				}
				return in;
			}

			/**
			* @brief The reflections pass's steps (AE 107146, its ray march 0x1414d54b0 and blur 0x1414d3fe0): the mask downsample at divider 2
			* or 3 (raster) or 4 (compute), the ray march into kSSR_RAW, and the blur into kSSR_BLURRED0 and kSSR.
			*/
			std::vector<NativeStep> ReflectionSteps(const ReflectionInputs& a_in)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				const bool raster = a_in.divider > 1 && a_in.divider != 4;
				if (a_in.divider == 4) {
					auto step = WorldStep(WorldScope::Reflections, E::ISDownsampleIgnoreBrightestCS, Variant::Parity(a_in.normals), 19);
					step.compute = true;
					SetId(step.rows, 0, 1.0f / a_in.main.first, 1.0f / a_in.main.second);
					SetBits(step.rows, 0, 2, 4);
					for (std::uint32_t t = 0; t < 4; ++t)
						SetId(step.rows, 1 + t, kSsrMaskTaps[t][0], kSsrMaskTaps[t][1], kSsrMaskTaps[t][2], kSsrMaskTaps[t][3]);
					step.groups = { (static_cast<std::uint32_t>(a_in.mask.first) * 4 + kSsrMaskGrid - 1) / kSsrMaskGrid, static_cast<std::uint32_t>(a_in.mask.second), 1 };
					steps.push_back(std::move(step));
				} else if (raster) {
					auto step = WorldStep(WorldScope::Reflections, E::ISDownsampleIgnoreBrightest, Variant::Parity(a_in.normals), 17);
					SetId(step.rows, 0, 1.0f / a_in.main.first, 1.0f / a_in.main.second);
					SetBits(step.rows, 0, 2, 4);
					SetBits(step.rows, 0, 3, 1);
					for (std::uint32_t t = 0; t < 4; ++t)
						SetId(step.rows, 1 + t, kSsrMaskTaps[t][0], kSsrMaskTaps[t][1], kSsrMaskTaps[t][2], kSsrMaskTaps[t][3]);
					steps.push_back(std::move(step));
				}
				auto ray = WorldStep(WorldScope::Reflections, E::ISReflectionsRayTracing, raster ? Variant::kRayMarchMask : Variant::Parity(a_in.normals), 2);
				SetId(ray.rows, 0, a_in.ray[0], a_in.ray[1], a_in.ray[2], a_in.ray[3]);
				SetId(ray.rows, 1, a_in.point[0], a_in.point[1], a_in.point[2], 0.0f);
				steps.push_back(std::move(ray));
				if (a_in.blur) {
					auto h = WorldStep(WorldScope::Reflections, E::ISReflectionBlurHCS, 0, 2);
					SetBlurCs(h, a_in.raw, a_in.blurred, a_in.ratios.first, a_in.ratios.second, false, a_in.gridX);
					steps.push_back(std::move(h));
					auto v = WorldStep(WorldScope::Reflections, E::ISReflectionBlurVCS, 0, 2);
					SetBlurCs(v, a_in.blurred, TargetSize(RE::RENDER_TARGET::kSSR), a_in.ratios.first, a_in.ratios.second, true, a_in.gridY);
					steps.push_back(std::move(v));
				}
				return steps;
			}

			/** @brief RenderSSAO's inputs, read at its hook. The camera is the current one, as the engine reads it. */
			struct SsaoInputs
			{
				float nearZ = 0, farZ = 0, frustumX = 1, frustumY = 1;  // frustumX = 2 / (right - left), frustumY = 2 / (top - bottom)
				std::uint32_t width = 0, height = 0;  // kMAIN
				std::uint32_t levels = 0, engineLevels = 0;  // the levels the world draws (WorldSaoLevels), and the engine's count
				std::uint32_t cameraWidth = 0, cameraHeight = 0;  // kSAO_CAMERAZ's, which native mode may scale up (NativeCameraZExtent)
				bool contrastOn = false, half = false, temporal = false;
				float power = 0, bias = 0, radius = 0, row3x = 0, row3z = 0, contrast = 0, cameraZw = 0;
				float angle = 0;
				std::uint16_t normals = 0, history = 0;  // the normals parity; the history CS writes (its frame parity)
				bool draws = true, focus = false;        // as WorldFields' saoDraws and saoFocus
			};

			/** @brief The random angle RenderSSAO draws each first call. CS's own generator: only the distribution is the engine's. */
			float SsaoAngle()
			{
				static std::mt19937 s_random{ 5489u };
				return static_cast<float>(s_random()) * kSaoAngle;
			}

			/** @brief The current camera's frustum and position, as RenderSSAO reads them. */
			struct CameraValues
			{
				RE::NiFrustum frustum{};
				std::array<float, 3> position{};
			};

			/** @brief The current camera at RenderSSAO's calls: the the drawn camera, whose eye and frustum the depth was drawn with. */
			CameraValues CurrentCamera()
			{
				const auto& view = Snapshot::FrameCamera::View();
				return { view.frustum, { view.position.x, view.position.y, view.position.z } };
			}

			SsaoInputs ReadSsao()
			{
				const auto s = WorldSettingsNow();
				const auto camera = CurrentCamera();
				SsaoInputs in;
				in.nearZ = camera.frustum.fNear;
				in.farZ = camera.frustum.fFar;
				in.frustumX = 1.0f / (camera.frustum.fRight - camera.frustum.fLeft);
				in.frustumX += in.frustumX;
				in.frustumY = 1.0f / (camera.frustum.fTop - camera.frustum.fBottom);
				in.frustumY += in.frustumY;
				// The adopted shapes: in native mode the world's targets and the camera depth follow the render size.
				const auto shapes = Frame::Vars::Adopted(Frame::Vars::EngineTargetShapes());
				const auto& main = shapes.colours[RE::RENDER_TARGET::kMAIN];
				const auto& cameraDepth = shapes.colours[RE::RENDER_TARGET::kSAO_CAMERAZ];
				in.width = main.width;
				in.height = main.height;
				in.cameraWidth = cameraDepth.width;
				in.cameraHeight = cameraDepth.height;
				in.levels = WorldSaoLevels(s.saoLevels);
				in.engineLevels = s.saoLevels;
				in.contrastOn = s.saoContrastOn;
				in.half = s.saoHalf;
				in.temporal = s.saoTemporal;
				in.power = s.saoPower;
				in.bias = s.saoBias;
				in.radius = s.saoRadius;
				in.row3x = s.saoRow3x;
				in.row3z = s.saoRow3z;
				in.contrast = s.saoContrast;
				in.cameraZw = s.saoCameraZw;
				in.angle = SsaoAngle();
				in.draws = SaoDraws(s);
				const auto* inputs = SnapshotInputs();
				in.focus = inputs && inputs->FocusFromDepth();
				in.normals = EngineNormalsParity();
				in.history = static_cast<std::uint16_t>(Frame::Driver::Current().parity);
				return in;
			}

			/** @brief The focus distance alone: the values the camera Z and its levels would be drawn with, for FocusDepthCS.hlsl. */
			NativeStep FocusStep(const SsaoInputs& a_in)
			{
				auto step = WorldStep(WorldScope::Ssao, kFocusDepthEffect, 0, 3);
				SetId(step.rows, 0, a_in.farZ * a_in.nearZ, a_in.nearZ - a_in.farZ, a_in.farZ, a_in.cameraZw);
				SetBits(step.rows, 1, 0, a_in.width);
				SetBits(step.rows, 1, 1, a_in.height);
				std::uint32_t contrast = 1;
				while ((a_in.height >> (contrast - 1)) > 16)
					++contrast;
				SetBits(step.rows, 1, 2, a_in.contrastOn ? contrast : 0u);
				SetId(step.rows, 2, 1.0f / (a_in.contrast + kDofEpsilon));
				step.compute = true;
				step.groups = { 1, 1, 1 };
				return step;
			}

			/**
			* @brief RenderSSAO's first call (AE 107245): camera Z, its minify levels (the first level at most 16 high in the contrast form),
			* the raw AO into CS's history of this frame's parity, and its blur into CS's kSAO.
			* Only what this frame reads is drawn: with SAO off, the depth of field's focus distance, or nothing.
			*/
			std::vector<NativeStep> SsaoSteps(const SsaoInputs& a_in)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				if (!a_in.draws) {
					if (a_in.focus && a_in.engineLevels > kFocusLevel)
						steps.push_back(FocusStep(a_in));
					return steps;
				}
				const float w = static_cast<float>(a_in.cameraWidth), h = static_cast<float>(a_in.cameraHeight);
				auto cameraZ = WorldStep(WorldScope::Ssao, E::ISSAOCameraZ, 0, 2);
				SetId(cameraZ.rows, 0, a_in.farZ * a_in.nearZ, a_in.nearZ - a_in.farZ, a_in.farZ, a_in.cameraZw);
				SetId(cameraZ.rows, 1, w, h);
				steps.push_back(std::move(cameraZ));
				bool contrast = a_in.contrastOn;
				for (std::uint32_t level = 1; level < a_in.levels; ++level) {
					const auto lw = static_cast<float>(a_in.cameraWidth >> (level - 1));
					const auto lhBits = a_in.cameraHeight >> (level - 1);
					const auto lh = static_cast<float>(lhBits);
					const bool form = contrast && lhBits <= 16;
					auto step = WorldStep(WorldScope::Ssao, form ? E::ISMinifyContrast : E::ISMinify, static_cast<std::uint16_t>(level), 3);
					SetId(step.rows, 0, lw, lh, level < 5 ? kSaoMinifyHalf / lw : 0.0f, level < 5 ? kSaoMinifyHalf / lh : 0.0f);
					if (form) {
						SetId(step.rows, 1, 1.0f / (a_in.contrast + kDofEpsilon));
						contrast = false;
					}
					SetBits(step.rows, 2, 0, level == 1 ? 1u : 0u);
					steps.push_back(std::move(step));
				}
				const auto width = a_in.half ? a_in.width >> 1 : a_in.width;
				const auto height = a_in.half ? a_in.height >> 1 : a_in.height;
				const float sw = static_cast<float>(width), sh = static_cast<float>(height);
				auto raw = WorldStep(WorldScope::Ssao, a_in.temporal ? E::ISSAORawAO : E::ISSAORawAONoTemporal, Variant::SaoRawAo(a_in.normals, a_in.history), 4);
				SetId(raw.rows, 0, kSaoProjection / (sw * a_in.frustumX), kSaoProjection / (sh * a_in.frustumY), 1.0f / a_in.frustumX, 1.0f / a_in.frustumY);
				SetId(raw.rows, 1, a_in.angle, a_in.radius * kSaoRadiusScale, a_in.bias, a_in.power / std::pow(a_in.radius, kSaoPowerExponent));
				SetId(raw.rows, 2, sw, sh, 1.0f / sw, 1.0f / sh);
				SetId(raw.rows, 3, a_in.row3x, a_in.radius * a_in.radius, a_in.row3z,
					(a_in.farZ * a_in.nearZ) / ((a_in.nearZ - a_in.farZ) * kSaoDepthScale + a_in.farZ));
				steps.push_back(std::move(raw));
				auto blurH = WorldStep(WorldScope::Ssao, E::ISSAOBlurH, Variant::SaoBlurH(a_in.history), 1);
				SetId(blurH.rows, 0, sw, sh, 1.0f / sw, 1.0f / sh);
				steps.push_back(std::move(blurH));
				auto blurV = WorldStep(WorldScope::Ssao, E::ISSAOBlurV, 0, 1);
				SetId(blurV.rows, 0, sw, sh, 1.0f / sw, 1.0f / sh);
				steps.push_back(std::move(blurV));
				if (a_in.focus && a_in.engineLevels > kFocusLevel)
					steps.push_back(FocusStep(a_in));
				return steps;
			}

			/** @brief RenderSSAO's second call's inputs, read at its hook. */
			struct CompositeInputs
			{
				std::uint8_t form = 2;  // 0 SAO, 1 SAO and fog, 2 fog
				std::uint16_t normals = 0;
				bool blur = false;
				NativeSteps::Rows rows;  // the eleven rows every form shares
			};

			CompositeInputs ReadComposite(std::uintptr_t a_sao)
			{
				const auto& w = WG();
				const auto s = WorldSettingsNow();
				CompositeInputs in;
				// The portal fog is the snapshot's (WorldSettingsNow).
				const bool sao = SaoDraws(s);
				const bool fogged = s.portalFog && s.saoFog;
				const auto& fog = s.portalFogValues;
				in.form = static_cast<std::uint8_t>(sao ? (fogged ? 1 : 0) : 2);
				in.normals = EngineNormalsParity();
				in.blur = s.ssrBlur;
				auto& rows = in.rows;
				rows = ExplicitRows(11);
				const auto camera = CurrentCamera();
				if (fogged) {
					const float nearFog = fog[6], farFog = fog[7];
					if (farFog == nearFog)
						SetId(rows, 0, kNoFogRange[0], kNoFogRange[1], kNoFogRange[2], kNoFogRange[3]);
					else {
						const float scale = 1.0f / (farFog - nearFog);
						SetId(rows, 0, scale * nearFog, scale, fog[8], fog[9]);
					}
					const auto* block = NativeBlock();
					const float range = block ? block->inputs.range : 0.0f;
					SetId(rows, 1, fog[0], fog[1], fog[2], range);
					SetId(rows, 2, fog[3], fog[4], fog[5], range);
				}
				SetId(rows, 3, camera.frustum.fNear, camera.frustum.fFar);
				SetId(rows, 4, s.sunDirection[0], s.sunDirection[1], s.sunDirection[2]);
				// w is the shader's improved snow switch, which CS keeps off.
				SetId(rows, 5, camera.position[0], camera.position[1], camera.position[2], 0.0f);
				const bool noise = s.sparkleNoise;
				SetId(rows, 6, s.sparkle[0], s.sparkle[5], s.sparkle[2], noise ? s.sparkle[1] + kSparkleNoiseDensity : s.sparkle[1]);
				SetId(rows, 7, noise ? s.sparkle[3] + 1.0f : s.sparkle[3], s.sparkle[4], s.sparkleToggle ? 1.0f : 0.0f, s.sparkleOnly ? 1.0f : 0.0f);
				SetId(rows, 8, s.sparkleNoAo ? 1.0f : 0.0f, s.sparkleMaxDistance, noise ? 1.0f : 0.0f);
				std::array<float, 3> colour{};
				switch (s.sparkleColourMode) {
				case 0:
					colour = { Field<float>(a_sao, 0x58), Field<float>(a_sao, 0x5c), Field<float>(a_sao, 0x60) };
					break;
				case 1:
					colour = { Field<float>(a_sao, 0x64), Field<float>(a_sao, 0x68), Field<float>(a_sao, 0x6c) };
					break;
				case 2:
					colour = s.sunColour;
					break;
				case 3:
					colour = s.sparkleColour;
					break;
				default:
					break;
				}
				SetId(rows, 9, s.sparkleShadow, colour[0], colour[1], colour[2]);
				// Main::RenderWorld copies the reflections' activity into saoReflections just before the composite: a render read.
				SetId(rows, 10, s.ssrCompositeA * kSsrCompositeScale, s.ssrCompositeB, *w.saoReflections ? 1.0f : 0.0f);
				return in;
			}

			/** @brief RenderSSAO's second call: the composite of its form into kMAIN. Only called where it draws (WorldCompositeDraws). */
			NativeStep CompositeStep(const CompositeInputs& a_in)
			{
				using E = Effects;
				constexpr std::array<E::ImageSpaceEffectEnum, 3> kForms{ E::ISSAOCompositeSAO, E::ISSAOCompositeSAOFog, E::ISSAOCompositeFog };
				const auto variant = Variant::SaoComposite(a_in.form, a_in.blur, a_in.normals);
				NativeStep step{ .key = { WorldScope::SsaoComposite, kForms[a_in.form], variant }, .effect = EffectIndex(kForms[a_in.form]) };
				step.rows = a_in.rows;
				return step;
			}

			/**
			* @brief The water blend's row (AE 107285): the current camera's near and far, the menu flag, and how far the eye moved. The far
			* plane here is the one the render half set for the water (not the snapshot camera's), so the camera stays a render read.
			*/
			NativeStep WaterBlendStep()
			{
				// The world camera inside the post-resolve's depth shift window, and the frame camera's eyes.
				const auto planes = ::RenderGraph::Engine::Native::WorldPass::CameraPlanes(true);
				const float nearPlane = planes[0], farPlane = planes[1];
				const auto& camera = Snapshot::FrameCamera::Main().data;
				const RE::NiPoint3 now{ camera.CameraPosAdjust.x, camera.CameraPosAdjust.y, camera.CameraPosAdjust.z };
				const RE::NiPoint3 before{ camera.CameraPreviousPosAdjust.x, camera.CameraPreviousPosAdjust.y, camera.CameraPreviousPosAdjust.z };
				const float dx = before.x - now.x, dy = before.y - now.y, dz = before.z - now.z;
				const float moved = (std::max)(1.0f - std::sqrt(dy * dy + dx * dx + dz * dz) * kWaterMoveScale, 0.0f);
				const auto* block = NativeBlock();
				const bool menu = block && block->inputs.menu;
				// The history alternates every render, as TAA's and SAO's: the motion vectors go back one render, so the blend must read what
				// the last render wrote. The snapshot's frame counter stands still while a snapshot repeats.
				const auto history = Frame::Driver::Current().parity;
				auto step = WorldStep(WorldScope::WaterBlend, Effects::ISWaterBlend, Variant::WaterBlend(history, EngineNormalsParity()), 1);
				SetId(step.rows, 0, nearPlane, farPlane, menu ? 1.0f : 0.0f, moved);
				return step;
			}

			/** @brief Clears one of the water blend's histories to zero, before the blend: zero coverage is no history. */
			void ClearWaterHistory(RE::RENDER_TARGET a_target)
			{
				constexpr FLOAT kZero[4]{};
				auto* view = REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[a_target].RTV);
				if (view && !RenderGraph::Engine::Skeleton::Sites::TakeColourClear(globals::d3d::context, view, kZero))
					globals::d3d::context->ClearRenderTargetView(Tripwire::Unwrap(view), kZero);
			}

			/** @brief Takes the water blend effect's clear request (ImageSpaceManager +0x200, +0x0C): whether it asks for its histories' clear. */
			bool TakeWaterClear()
			{
				// In guest mode the engine's own water blend takes it.
				if (!Native::Active())
					return false;
				const auto base = ManagerBase();
				const auto blend = base ? Field<std::uintptr_t>(base, 0x200) : 0;
				return blend && (std::exchange(Field<std::int32_t>(blend, 0x0c), 0) & 1);
			}
		}
	}

	namespace NativePost
	{
		WorldGlobals& WG()
		{
			static WorldGlobals globals;
			return globals;
		}

		void ResolveWorldGlobals()
		{
			auto& w = WG();
			w.ssrCamera = At<RE::NiCamera*>(528113, 415058);
			w.ssrBlur = At<bool>(528114, 415059);
			w.ssrDownsample = At<bool>(513568, 391448);
			w.ssrDivider = At<std::int32_t>(513454, 391287);
			w.ssrRay = { At<float>(513558, 391433), At<float>(513560, 391436), At<float>(513564, 391442) };
			w.saoPower = At<float>(528115, 415060);
			w.saoBias = At<float>(528116, 415061);
			w.saoRadius = At<float>(528117, 415062);
			w.saoRow3x = At<float>(528118, 415063);
			w.saoRow3z = At<float>(528119, 415064);
			w.saoContrast = At<float>(528120, 415065);
			w.saoCameraZw = At<float>(528121, 415066);
			w.saoHalf = At<bool>(528122, 415067);
			w.saoContrastOn = At<bool>(528124, 415069);
			w.saoFog = At<bool>(528125, 415070);
			w.saoReflections = At<bool>(528127, 415072);
			w.saoLevels = At<std::uint32_t>(528105, 415050);
			w.saoTemporal = At<bool>(513569, 391450);
			w.sparkleToggle = At<bool>(513589, 391479);
			w.sparkleOnly = At<bool>(513591, 391482);
			w.sparkle = { At<float>(513593, 391485), At<float>(513595, 391488), At<float>(513597, 391491), At<float>(513599, 391494), At<float>(513601, 391497),
				At<float>(513603, 391500) };
			w.sparkleNoAo = At<bool>(513605, 391503);
			w.sparkleMaxDistance = At<float>(513607, 391506);
			w.sparkleNoise = At<bool>(513609, 391509);
			w.sparkleShadow = At<float>(513611, 391512);
			w.sparkleColourMode = At<std::int32_t>(513613, 391515);
			w.sparkleColour = { At<float>(513615, 391518), At<float>(513617, 391521), At<float>(513619, 391524) };
			w.ssrCompositeA = At<float>(513552, 391424);
			w.ssrCompositeB = At<float>(513566, 391445);
			w.portalIndex = At<std::int32_t>(513241, 390982);
			w.portalFog = reinterpret_cast<decltype(w.portalFog)>(REL::RelocationID(98984, 105637).address());
			w.shaderState = At<std::uintptr_t>(513211, 390951);
		}

		WorldSettings ReadWorldSettings()
		{
			const auto& w = WG();
			WorldSettings s;
			s.ssrBlur = *w.ssrBlur;
			s.ssrDownsample = *w.ssrDownsample;
			s.ssrDivider = *w.ssrDivider;
			s.ssrRay = { *w.ssrRay[0], *w.ssrRay[1], *w.ssrRay[2] };
			s.saoPower = *w.saoPower;
			s.saoBias = *w.saoBias;
			s.saoRadius = *w.saoRadius;
			s.saoRow3x = *w.saoRow3x;
			s.saoRow3z = *w.saoRow3z;
			s.saoContrast = *w.saoContrast;
			s.saoCameraZw = *w.saoCameraZw;
			s.saoHalf = *w.saoHalf;
			s.saoContrastOn = *w.saoContrastOn;
			s.saoFog = *w.saoFog;
			s.saoTemporal = *w.saoTemporal;
			s.blurCameraGate = *G().blurCameraGate;
			s.saoLevels = *w.saoLevels;
			s.sparkleToggle = *w.sparkleToggle;
			s.sparkleOnly = *w.sparkleOnly;
			s.sparkleNoAo = *w.sparkleNoAo;
			s.sparkleNoise = *w.sparkleNoise;
			for (std::size_t i = 0; i < s.sparkle.size(); ++i)
				s.sparkle[i] = *w.sparkle[i];
			s.sparkleMaxDistance = *w.sparkleMaxDistance;
			s.sparkleShadow = *w.sparkleShadow;
			s.sparkleColourMode = *w.sparkleColourMode;
			s.sparkleColour = { *w.sparkleColour[0], *w.sparkleColour[1], *w.sparkleColour[2] };
			s.ssrCompositeA = *w.ssrCompositeA;
			s.ssrCompositeB = *w.ssrCompositeB;
			// The sun's direction: its shadow light's world rotation, first column, normalised (zero when shorter than kSunLength).
			const auto shadowSceneNode = *w.shaderState;  // State::shadowSceneNode[0]
			if (const auto sun = Field<std::uintptr_t>(shadowSceneNode, 0x210)) {
				const auto light = Field<std::uintptr_t>(sun, 0x48);
				const float x = Field<float>(light, 0x7c), y = Field<float>(light, 0x88), z = Field<float>(light, 0x94);
				const float length = std::sqrt(y * y + x * x + z * z);
				if (length > kSunLength) {
					const float inverse = 1.0f / length;
					s.sunDirection = { inverse * x, inverse * y, inverse * z };
				}
			}
			if (const auto sunLight = Field<std::uintptr_t>(shadowSceneNode, 0x200)) {
				const auto light = Field<std::uintptr_t>(sunLight, 0x48);
				s.sunColour = { Field<float>(light, 0x11c), Field<float>(light, 0x120), Field<float>(light, 0x124) };
			}
			if (const auto base = ManagerBase()) {
				const auto reflections = Field<std::uintptr_t>(base, 0x1c0);
				s.ssrOn = reflections && Field<bool>(reflections, 0x10);
				const auto sao = Field<std::uintptr_t>(base, 0x1c8);
				s.saoOn = sao && Field<bool>(sao, 0x50);
			}
			if (const auto fog = w.portalFog(*w.portalIndex)) {
				s.portalFog = true;
				constexpr std::array<std::uintptr_t, 10> kFogOffsets{ 0x38, 0x3c, 0x40, 0x44, 0x48, 0x4c, 0x50, 0x54, 0x84, 0x88 };
				for (std::size_t i = 0; i < kFogOffsets.size(); ++i)
					s.portalFogValues[i] = Field<float>(fog, kFogOffsets[i]);
			}
			return s;
		}

		void CaptureBlock(Snapshot::Builder& a_builder)
		{
			if (!G().ready)
				return;
			static std::uint32_t s_adaptResets = 0, s_taaResets = 0, s_waterClears = 0;
			Block block;
			ReadGameA(block.inputs);
			ReadGameB(block.inputs);
			block.world = ReadWorldSettings();
			block.lensFlares = ReadLensFlares();
			if (a_builder.Built().kind == Snapshot::FrameKind::World && *G().adaptReset) {
				*G().adaptReset = false;
				++s_adaptResets;
			}
			if (*G().taaReset) {
				*G().taaReset = false;
				++s_taaResets;
			}
			if (TakeWaterClear())
				++s_waterClears;
			block.waterClears = s_waterClears;
			block.adaptResets = s_adaptResets;
			block.taaResets = s_taaResets;
			CaptureScreenshots(block);
			a_builder.Set(block);
		}

		void CaptureFirstFrames(Snapshot::Builder& a_builder)
		{
			if (!G().ready)
				return;
			Block block;
			ReadGameA(block.inputs);
			a_builder.Set(block);
		}

		bool TaaResetDue()
		{
			auto& r = R();
			const auto frame = Snapshot::Render().frame;
			if (r.taaResetFrame == frame)
				return r.taaResetNow;
			r.taaResetFrame = frame;
			r.taaResetNow = false;
			const auto* block = NativeBlock();
			const auto& snapshot = Snapshot::Current();
			if (!block || !snapshot || snapshot->kind != Snapshot::FrameKind::World || block->taaResets == r.taaResets)
				return false;
			r.taaResets = block->taaResets;
			r.taaResetNow = true;
			if (++r.taaResetsApplied <= 16)
				logger::info("[ORG] native post chain: TAA history reset from the game's request (count {}, snapshot {}, render frame {})", r.taaResets,
					snapshot->id, frame);
			return true;
		}

		void SetBits(NativeSteps::Rows& a_rows, std::uint32_t a_row, std::uint32_t a_column, std::uint32_t a_bits)
		{
			std::memcpy(a_rows.bytes.data() + (a_rows.offsets[a_row] + a_column) * 4u, &a_bits, 4);
		}

		NativeStep SnowCopyStep()
		{
			const auto shapes = Frame::Vars::Adopted(Frame::Vars::EngineTargetShapes());
			const auto& main = shapes.colours[RE::RENDER_TARGET::kMAIN];
			auto step = WorldStep(WorldScope::Snow, Effects::ISCopySubRegionCS, 0, 2);
			SetBits(step.rows, 0, 2, main.width);
			SetBits(step.rows, 0, 3, main.height);
			step.compute = true;
			step.groups = { (main.width + 7) >> 3, (main.height + 7) >> 3, 1 };
			return step;
		}

		bool HasWorld(std::string_view a_what)
		{
			const char* why = !Usable()                   ? "the ImageSpace steps can't be taken now" :
			                  !World().group.Registered() ? "the world's steps are not registered" :
			                  !G().ready                  ? "the engine's settings were not found" :
			                                                nullptr;
			if (why)
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Ui, fmt::format("{}: {}; nothing is drawn", a_what, why));
			return !why;
		}

		void StageScope(ScopeKind a_kind, const std::vector<NativeStep>& a_steps)
		{
			EnterScope(a_kind);
			for (const auto& step : a_steps)
				Stage(step);
			LeaveScope();
		}

		void RunReflections()
		{
			ZoneScopedN("CS.PostNative.Reflections");
			auto& r = R();
			const auto& g = G();
			const auto ssr = Field<std::uintptr_t>(ManagerBase(), 0x1c0);
			++r.native[4];
			if (!ssr || !Field<bool>(ssr, 0x10))
				return;
			auto* camera = reinterpret_cast<RE::NiCamera*>(Field<std::uintptr_t>(*g.worldSceneGraph, 0x128));
			// No render state is written back here or in the passes below: nothing after them reads the camera data or targets a pass leaves
			// (the driver leaves the resolve functions' end state itself).
			*WG().ssrCamera = camera;
			const auto in = ReadReflections();
			// The normals target it keeps (+0x34): the downsampled mask after the raster downsample, else the frame's normals.
			Field<std::int32_t>(ssr, 0x34) = in.divider > 1 && in.divider != 4 ? static_cast<std::int32_t>(RE::RENDER_TARGET::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED) :
			                                                                     static_cast<std::int32_t>(RE::RENDER_TARGET::kNORMAL_TAAMASK_SSRMASK) + in.normals;
			StageScope(ScopeKind::Reflections, ReflectionSteps(in));
			Field<bool>(ssr, 0x11) = true;
		}

		void RunSsao(bool a_composite)
		{
			ZoneScopedN("CS.PostNative.Ssao");
			const auto sao = Field<std::uintptr_t>(ManagerBase(), 0x1c8);
			++R().native[5];
			if (a_composite) {
				StageScope(ScopeKind::SSAO, { CompositeStep(ReadComposite(sao)) });
				return;
			}
			auto& counter = Field<std::int32_t>(sao, 0x54);
			counter = counter + 1 > 1 ? 0 : counter + 1;
			StageScope(ScopeKind::SSAO, SsaoSteps(ReadSsao()));
		}

		void RunWaterBlend()
		{
			ZoneScopedN("CS.PostNative.WaterBlend");
			const auto blend = Field<std::uintptr_t>(ManagerBase(), 0x200);
			++R().native[6];
			if (!Field<bool>(blend, 0x08))
				return;
			// As WaterBlendStep's histories: odd parity writes kWATER_2 and reads kWATER_1.
			const bool odd = Frame::Driver::Current().parity != 0;
			const auto output = odd ? RE::RENDER_TARGET::kWATER_2 : RE::RENDER_TARGET::kWATER_1;
			const auto previous = odd ? RE::RENDER_TARGET::kWATER_1 : RE::RENDER_TARGET::kWATER_2;
			const auto shapes = Frame::Vars::Adopted(Frame::Vars::EngineTargetShapes());
			const auto& shape = shapes.colours[previous];
			const auto* block = NativeBlock();
			const Frame::TemporalHistory::Key key{ shape.width, shape.height, block ? block->waterClears : 0u };
			auto& history = R().waterHistory;
			// The blend discards the pixels without water, which would keep older water for the next render to blend with.
			ClearWaterHistory(output);
			// The game's request clears kRAW_WATER too, but here that holds the water this frame just drew, the blend's source.
			if (!history.Valid(key))
				ClearWaterHistory(previous);
			StageScope(ScopeKind::Effect, { WaterBlendStep() });
			history.Written(key);
		}
	}
}
