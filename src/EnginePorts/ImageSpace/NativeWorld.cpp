// The reflections pass (SE 100428 / AE 107146), RenderSSAO's two calls (100520 / 107245) and the water blend (100550 / 107285), staged from the
// values their engine code reads. Pairs of ids are SE/AE.

#include "Compat/LocalMapEnhanced.h"
#include "Compat/LocalMapUpgrade.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/Hooks.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WorldPass.h"
#include "Snapshot/EngineReads.h"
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
			// The engine's constants, the same in SE and AE.
			constexpr std::array<float, 3> kSsrPoint{ 0.0f, 0.0f, 1.0f };  // the point the ray march's row 1 takes to view space
			// The mask downsample's taps, in the engine's order.
			constexpr std::array<std::array<float, 4>, 4> kSsrMaskTaps{ { { -1.0f, -1.0f, 0.25f, 0.0f }, { -1.0f, 1.0f, 0.25f, 0.0f }, { 1.0f, -1.0f, 0.25f, 0.0f },
				{ 1.0f, 1.0f, 0.25f, 0.0f } } };
			constexpr float kSaoAngle = 7.3145906e-10f;  // pi / 2^32, a random 32-bit number to an angle
			constexpr float kSaoProjection = -2.0f;
			constexpr float kSaoRadiusScale = 100.0f;
			constexpr float kSaoPowerExponent = 6.0f;
			constexpr float kSaoDepthScale = 0.01f;
			constexpr float kSaoMinifyHalf = 0.5f;
			constexpr std::array<float, 4> kNoFogRange{ 5000000.0f, 0.1f, 1.0f, 0.0f };  // fog with equal near and far
			constexpr float kSsrCompositeScale = 0.8f;
			constexpr float kWaterMoveScale = 0.025f;

			WorldSettings WorldSettingsNow()
			{
				const auto* block = NativeBlock();
				return block ? block->world : WorldSettings{};
			}

			/** @brief Zero rows, by register. */
			NativeStep WorldStep(WorldScope a_scope, Effects::ImageSpaceEffectEnum a_effect, const StepVariant& a_variant, std::uint32_t a_rows)
			{
				NativeStep step{ .key = { a_scope, a_effect, a_variant }, .effect = EffectIndex(a_effect) };
				step.rows = ExplicitRows(a_rows);
				return step;
			}

			/**
			* @brief GRIDSIZE_X or GRIDSIZE_Y from the shader's first macro (vfunc 0x68), as the engine's blur reads it (AE 107209). Kept per shader.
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
					RenderGraph::Fatal("ImageSpace", fmt::format("post chain: a compute blur's first macro is not {}", a_name));
				return s_sizes[a_shader] = static_cast<std::uint32_t>(std::atoi(macro[1]));
			}

			struct ReflectionInputs
			{
				std::uint16_t normals = 0;  // the normals parity (AE 107177)
				std::int32_t divider = 0;   // 0 without the mask downsample
				bool blur = false;
				std::array<float, 4> ray{};
				std::array<float, 3> point{};  // kSsrPoint in the world camera's view space
				std::uint32_t gridX = 0, gridY = 0;
			};

			/** @brief Render owner, after the camera data is set. */
			ReflectionInputs ReadReflections()
			{
				const auto s = WorldSettingsNow();
				ReflectionInputs in;
				in.normals = EngineNormalsParity();
				if (s.ssrDownsample && s.ssrDivider > 1)
					in.divider = s.ssrDivider;
				in.blur = s.ssrBlur;
				const float radius = s.ssrRay[0];
				in.ray = { radius, s.ssrRay[1], s.ssrRay[2], 1.0f / radius };
				// The ray march takes row 1 as the water's up direction in view space (AE 107239). It reads depth and projection with the drawn
				// camera, so the snapshot's own view would tilt every reflection by late look's pitch.
				const std::array<float, 16> view = Snapshot::FrameCamera::View().view;
				for (std::uint32_t c = 0; c < 3; ++c)
					in.point[c] = kSsrPoint[1] * view[4 + c] + kSsrPoint[0] * view[c] + kSsrPoint[2] * view[8 + c] + view[12 + c];
				if (in.blur) {
					const auto blur = Field<std::uintptr_t>(ManagerBase(), 0x188);
					in.gridX = GridSize(Field<std::uintptr_t>(blur, 0x10), "GRIDSIZE_X");
					in.gridY = GridSize(Field<std::uintptr_t>(blur, 0x18), "GRIDSIZE_Y");
				}
				return in;
			}

			/**
			* @brief AE 107146, its ray march AE 107239 and blur AE 107207: the mask downsample at divider 2 or 3, the ray march into kSSR_RAW, and
			* the blur into kSSR_BLURRED0 and kSSR.
			*/
			std::vector<NativeStep> ReflectionSteps(const ReflectionInputs& a_in)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				const bool raster = a_in.divider > 1 && a_in.divider != 4;
				if (raster) {
					auto step = WorldStep(WorldScope::Reflections, E::ISDownsampleIgnoreBrightest, { .normals = a_in.normals }, 17);
					const auto normals = InputExtent(step.key, 0);
					SetId(step.rows, 0, 1.0f / normals.first, 1.0f / normals.second);
					SetBits(step.rows, 0, 2, 4);
					SetBits(step.rows, 0, 3, 1);
					for (std::uint32_t t = 0; t < 4; ++t)
						SetId(step.rows, 1 + t, kSsrMaskTaps[t][0], kSsrMaskTaps[t][1], kSsrMaskTaps[t][2], kSsrMaskTaps[t][3]);
					steps.push_back(std::move(step));
				}
				auto ray = WorldStep(WorldScope::Reflections, E::ISReflectionsRayTracing, { .normals = raster ? 0u : a_in.normals, .masked = raster }, 2);
				SetId(ray.rows, 0, a_in.ray[0], a_in.ray[1], a_in.ray[2], a_in.ray[3]);
				SetId(ray.rows, 1, a_in.point[0], a_in.point[1], a_in.point[2], 0.0f);
				steps.push_back(std::move(ray));
				if (a_in.blur) {
					auto h = WorldStep(WorldScope::Reflections, E::ISReflectionBlurHCS, {}, 2);
					SetBlurCs(h, false, a_in.gridX);
					steps.push_back(std::move(h));
					auto v = WorldStep(WorldScope::Reflections, E::ISReflectionBlurVCS, {}, 2);
					SetBlurCs(v, true, a_in.gridY);
					steps.push_back(std::move(v));
				}
				return steps;
			}

			struct SsaoInputs
			{
				WorldSettings settings;
				float nearZ = 0, farZ = 0, frustumX = 1, frustumY = 1;  // frustumX = 2 / (right - left), frustumY = 2 / (top - bottom)
				std::uint32_t width = 0, height = 0;                    // kMAIN
				std::uint32_t cameraWidth = 0, cameraHeight = 0;        // kSAO_CAMERAZ's, which CS may scale up (NativeCameraZExtent)
				float angle = 0;
				std::uint16_t normals = 0, history = 0;  // the normals parity; the history CS writes
				bool draws = true, focus = false;        // as WorldFields' saoDraws, and saoFocus on a screen that has the distance
				bool half = false;                       // the size of the frame's SAO targets, which follow the setting a revision later
			};

			/** @brief A new one each first call. Only the distribution is the engine's. */
			float SsaoAngle()
			{
				static std::mt19937 s_random{ 5489u };
				return static_cast<float>(s_random()) * kSaoAngle;
			}

			SsaoInputs ReadSsao()
			{
				const auto s = WorldSettingsNow();
				// The drawn camera, whose eye and frustum the depth was drawn with.
				const auto& frustum = Snapshot::FrameCamera::View().frustum;
				SsaoInputs in{ .settings = s };
				in.nearZ = frustum.fNear;
				in.farZ = frustum.fFar;
				in.frustumX = 1.0f / (frustum.fRight - frustum.fLeft);
				in.frustumX += in.frustumX;
				in.frustumY = 1.0f / (frustum.fTop - frustum.fBottom);
				in.frustumY += in.frustumY;
				const auto shapes = Frame::Vars::Adopted(Frame::Vars::EngineTargetShapes());
				const auto& main = shapes.colours[RE::RENDER_TARGET::kMAIN];
				in.width = main.width;
				in.height = main.height;
				const auto [cameraWidth, cameraHeight] = OutputExtent({ WorldScope::Ssao, Effects::ISSAOCameraZ });
				in.cameraWidth = static_cast<std::uint32_t>(cameraWidth);
				in.cameraHeight = static_cast<std::uint32_t>(cameraHeight);
				in.angle = SsaoAngle();
				in.draws = SaoDraws(s);
				in.half = Frame::Vars::Adopted(Frame::Vars::EngineImageSpace()).saoHalf;
				const auto* inputs = SnapshotInputs();
				in.focus = inputs && inputs->FocusFromDepth() && HasFocusDistance(Frame::Vars::Adopted(Frame::Vars::DisplaySize()));
				in.normals = EngineNormalsParity();
				in.history = static_cast<std::uint16_t>(Frame::Driver::Current().parity);
				return in;
			}

			/** @brief The focus distance alone, for FocusDepthCS.hlsl. */
			NativeStep FocusStep(const SsaoInputs& a_in)
			{
				const auto& s = a_in.settings;
				auto step = WorldStep(WorldScope::Ssao, kFocusDepthEffect, {}, 3);
				SetId(step.rows, 0, a_in.farZ * a_in.nearZ, a_in.nearZ - a_in.farZ, a_in.farZ, s.saoCameraZw);
				SetBits(step.rows, 1, 0, a_in.width);
				SetBits(step.rows, 1, 1, a_in.height);
				std::uint32_t contrast = 1;
				while ((a_in.height >> (contrast - 1)) > 16)
					++contrast;
				SetBits(step.rows, 1, 2, s.saoContrastOn ? contrast : 0u);
				SetId(step.rows, 2, 1.0f / (s.saoContrast + kDofEpsilon));
				step.groups = { 1, 1, 1 };
				return step;
			}

			/**
			* @brief RenderSSAO's first call (AE 107245): camera Z, its minify levels (the first at most 16 high in the contrast form), the raw AO
			* into this parity's history, and its blur into kSAO. Only what this frame reads is drawn: with SAO off, the focus distance or nothing.
			*/
			std::vector<NativeStep> SsaoSteps(const SsaoInputs& a_in)
			{
				using E = Effects;
				const auto& s = a_in.settings;
				std::vector<NativeStep> steps;
				if (!a_in.draws) {
					if (a_in.focus)
						steps.push_back(FocusStep(a_in));
					return steps;
				}
				const float w = static_cast<float>(a_in.cameraWidth), h = static_cast<float>(a_in.cameraHeight);
				auto cameraZ = WorldStep(WorldScope::Ssao, E::ISSAOCameraZ, {}, 2);
				SetId(cameraZ.rows, 0, a_in.farZ * a_in.nearZ, a_in.nearZ - a_in.farZ, a_in.farZ, s.saoCameraZw);
				SetId(cameraZ.rows, 1, w, h);
				steps.push_back(std::move(cameraZ));
				bool contrast = s.saoContrastOn;
				for (std::uint32_t level = 1; level < Targets::kNativeCameraZLevels; ++level) {
					const auto lw = static_cast<float>(a_in.cameraWidth >> (level - 1));
					const auto lhBits = a_in.cameraHeight >> (level - 1);
					const auto lh = static_cast<float>(lhBits);
					const bool form = contrast && lhBits <= 16;
					auto step = WorldStep(WorldScope::Ssao, form ? E::ISMinifyContrast : E::ISMinify, { .index = level }, 3);
					SetId(step.rows, 0, lw, lh, level < 5 ? kSaoMinifyHalf / lw : 0.0f, level < 5 ? kSaoMinifyHalf / lh : 0.0f);
					if (form) {
						SetId(step.rows, 1, 1.0f / (s.saoContrast + kDofEpsilon));
						contrast = false;
					}
					SetBits(step.rows, 2, 0, level == 1 ? 1u : 0u);
					steps.push_back(std::move(step));
				}
				const auto width = a_in.half ? a_in.width >> 1 : a_in.width;
				const auto height = a_in.half ? a_in.height >> 1 : a_in.height;
				const float sw = static_cast<float>(width), sh = static_cast<float>(height);
				auto raw = WorldStep(WorldScope::Ssao, s.saoTemporal ? E::ISSAORawAO : E::ISSAORawAONoTemporal, { .parity = a_in.history, .normals = a_in.normals }, 4);
				SetId(raw.rows, 0, kSaoProjection / (sw * a_in.frustumX), kSaoProjection / (sh * a_in.frustumY), 1.0f / a_in.frustumX, 1.0f / a_in.frustumY);
				SetId(raw.rows, 1, a_in.angle, s.saoRadius * kSaoRadiusScale, s.saoBias, s.saoPower / std::pow(s.saoRadius, kSaoPowerExponent));
				SetId(raw.rows, 2, sw, sh, 1.0f / sw, 1.0f / sh);
				SetId(raw.rows, 3, s.saoRow3x, s.saoRadius * s.saoRadius, s.saoRow3z,
					(a_in.farZ * a_in.nearZ) / ((a_in.nearZ - a_in.farZ) * kSaoDepthScale + a_in.farZ));
				steps.push_back(std::move(raw));
				auto blurH = WorldStep(WorldScope::Ssao, E::ISSAOBlurH, { .parity = a_in.history }, 1);
				SetId(blurH.rows, 0, sw, sh, 1.0f / sw, 1.0f / sh);
				steps.push_back(std::move(blurH));
				auto blurV = WorldStep(WorldScope::Ssao, E::ISSAOBlurV, {}, 1);
				SetId(blurV.rows, 0, sw, sh, 1.0f / sw, 1.0f / sh);
				steps.push_back(std::move(blurV));
				if (a_in.focus)
					steps.push_back(FocusStep(a_in));
				return steps;
			}

			struct CompositeInputs
			{
				std::uint8_t form = 2;  // 0 SAO, 1 SAO and fog, 2 fog
				std::uint16_t normals = 0;
				bool blur = false;
				NativeSteps::Rows rows;  // every form shares them
			};

			CompositeInputs ReadComposite()
			{
				const auto s = WorldSettingsNow();
				CompositeInputs in;
				const bool sao = SaoDraws(s);
				const bool fogged = s.portalFog && s.saoFog;
				const auto& fog = s.portalFogValues;
				in.form = static_cast<std::uint8_t>(sao ? (fogged ? 1 : 0) : 2);
				in.normals = EngineNormalsParity();
				in.blur = s.ssrBlur;
				auto& rows = in.rows;
				rows = ExplicitRows(5);
				const auto& camera = Snapshot::FrameCamera::View();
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
				SetId(rows, 4, s.ssrCompositeA * kSsrCompositeScale, s.ssrCompositeB, s.ssrOn ? 1.0f : 0.0f);
				return in;
			}

			/** @brief Only called where WorldCompositeDraws holds. */
			NativeStep CompositeStep(const CompositeInputs& a_in)
			{
				using E = Effects;
				constexpr std::array<E::ImageSpaceEffectEnum, 3> kForms{ E::ISSAOCompositeSAO, E::ISSAOCompositeSAOFog, E::ISSAOCompositeFog };
				const StepVariant variant{ .normals = a_in.normals, .form = a_in.form, .blurred = a_in.blur };
				NativeStep step{ .key = { WorldScope::SsaoComposite, kForms[a_in.form], variant }, .effect = EffectIndex(kForms[a_in.form]) };
				step.rows = a_in.rows;
				return step;
			}

			/**
			* @brief The row (AE 107285): the camera's near and far, the menu flag, and how far the eye moved. The far plane is the one the render
			* half set for the water, not the snapshot camera's.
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
				// The history alternates every render, as the motion vectors go back one render. The snapshot's frame counter stands still while a
				// snapshot repeats.
				const auto history = Frame::Driver::Current().parity & 1u;
				auto step = WorldStep(WorldScope::WaterBlend, Effects::ISWaterBlend, { .parity = history, .normals = EngineNormalsParity() }, 1);
				SetId(step.rows, 0, nearPlane, farPlane, menu ? 1.0f : 0.0f, moved);
				return step;
			}

			/** @brief Zero coverage is no history. */
			void ClearWaterHistory(RE::RENDER_TARGET a_target)
			{
				constexpr float kZero[4]{};
				Skeleton::ClearColour(a_target, kZero);
			}

			/** @brief Takes the clear request (ImageSpaceManager +0x200, +0x0C). */
			bool TakeWaterClear()
			{
				const auto base = ManagerBase();
				const auto blend = base ? Field<std::uintptr_t>(base, 0x200) : 0;
				return blend && (std::exchange(Field<std::int32_t>(blend, 0x0c), 0) & 1);
			}
		}

		const WorldGlobals& WG()
		{
			static const WorldGlobals globals;
			return globals;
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
			s.ssrCompositeA = *w.ssrCompositeA;
			s.ssrCompositeB = *w.ssrCompositeB;
			const auto shadowSceneNode = *w.shaderState;  // State::shadowSceneNode[0]
			if (const auto sunLight = Field<std::uintptr_t>(shadowSceneNode, 0x200)) {
				const auto light = Field<std::uintptr_t>(sunLight, 0x48);
				s.sunColour = { Field<float>(light, 0x11c), Field<float>(light, 0x120), Field<float>(light, 0x124) };
			}
			if (const auto base = reinterpret_cast<std::uintptr_t>(CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton()))) {
				const auto reflections = Field<std::uintptr_t>(base, 0x1c0);
				s.ssrOn = reflections && Field<bool>(reflections, 0x10);
				const auto sao = Field<std::uintptr_t>(base, 0x1c8);
				s.saoOn = sao && Field<bool>(sao, 0x50);
				const auto blend = Field<std::uintptr_t>(base, 0x200);
				s.waterBlend = blend && Field<bool>(blend, 0x08);
			}
			if (const auto fog = w.portalFog(*w.portalIndex)) {
				s.portalFog = true;
				constexpr std::array<std::uintptr_t, 10> kFogOffsets{ 0x38, 0x3c, 0x40, 0x44, 0x48, 0x4c, 0x50, 0x54, 0x84, 0x88 };
				for (std::size_t i = 0; i < kFogOffsets.size(); ++i)
					s.portalFogValues[i] = Field<float>(fog, kFogOffsets[i]);
			}
			return s;
		}

		/**
		* @brief Game thread. Whether the engine cleared its adaptation (AE 107184: the race, mist and map menus and a console command). The clear
		* only empties the engine's adapted target while it holds one, so this gives it one again. Which one does not matter, as nothing reads it.
		*/
		bool TakeAdaptationClear()
		{
			auto& target = G().adapted->renderTarget;
			if (target != RE::RENDER_TARGET::kNONE)
				return false;
			target = RE::RENDER_TARGET::kHDR_DOWNSAMPLE1;
			return true;
		}

		void CaptureBlock(Snapshot::Builder& a_builder)
		{
			static std::uint32_t s_adaptResets = 0, s_taaResets = 0, s_waterClears = 0;
			if (a_builder.Built().worldLoaded)
				RestoreHooksOnce();
			Block block;
			ReadGameA(block.inputs);
			ReadGameB(block.inputs);
			block.world = ReadWorldSettings();
			block.lensFlares = ReadLensFlares();
			if (a_builder.Built().kind == Snapshot::FrameKind::World && *G().adaptReset) {
				*G().adaptReset = false;
				++s_adaptResets;
			}
			if (TakeAdaptationClear())
				++s_adaptResets;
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
			// A map mod's settings can change while the map is closed, so its file is read as the map opens.
			static bool s_mapWasOpen = false;
			if (const bool open = globals::state->isMapMenuOpen; std::exchange(s_mapWasOpen, open) != open && open) {
				Compat::LocalMapUpgrade::ReadSettings();
				Compat::LocalMapEnhanced::ReadSettings();
			}
			block.mapLook = ReadLocalMapLook();
			a_builder.Set(block);
		}

		void CaptureFirstFrames(Snapshot::Builder& a_builder)
		{
			Block block;
			ReadGameA(block.inputs);
			a_builder.Set(block);
		}

		void SetBits(NativeSteps::Rows& a_rows, std::uint32_t a_row, std::uint32_t a_column, std::uint32_t a_bits)
		{
			std::memcpy(a_rows.bytes.data() + (a_rows.offsets[a_row] + a_column) * 4u, &a_bits, 4);
		}

		NativeStep SnowCopyStep()
		{
			auto step = WorldStep(WorldScope::Snow, Effects::ISCopySubRegionCS, {}, 2);
			const auto main = InputExtent(step.key, 0);
			const auto width = static_cast<std::uint32_t>(main.first), height = static_cast<std::uint32_t>(main.second);
			SetBits(step.rows, 0, 2, width);
			SetBits(step.rows, 0, 3, height);
			step.groups = { (width + 7) >> 3, (height + 7) >> 3, 1 };
			return step;
		}

		bool HasWorld(std::string_view a_what)
		{
			const char* why = !Usable()                   ? "the ImageSpace steps can't be taken now" :
			                  !World().group.Registered() ? "the world's steps are not registered" :
			                                                nullptr;
			if (why)
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Count, fmt::format("{}: {}; nothing is drawn", a_what, why));
			return !why;
		}

		void StageScope(const std::vector<NativeStep>& a_steps)
		{
			EnterScope();
			for (const auto& step : a_steps)
				Stage(step);
			LeaveScope();
		}

		void RunSsao(bool a_composite)
		{
			ZoneScopedN("CS.PostNative.Ssao");
			if (a_composite)
				StageScope({ CompositeStep(ReadComposite()) });
			else
				StageScope(SsaoSteps(ReadSsao()));
		}

	}

	bool TaaResetDue()
	{
		using namespace NativePost;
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
			logger::info("[ORG] post chain: TAA history reset from the game's request (count {}, snapshot {}, render frame {})", r.taaResets,
				snapshot->id, frame);
		return true;
	}

	void NativeReflections()
	{
		using namespace NativePost;
		if (!HasWorld("the reflections pass"))
			return;
		ZoneScopedN("CS.PostNative.Reflections");
		if (!WorldSettingsNow().ssrOn)
			return;
		// No render state is written back here or below: nothing later reads the camera data or targets that the engine's passes leave.
		StageScope(ReflectionSteps(ReadReflections()));
	}

	void NativeWaterBlend()
	{
		using namespace NativePost;
		if (!ManagerBase() || !HasWorld("the water blend"))
			return;
		ZoneScopedN("CS.PostNative.WaterBlend");
		if (!WorldSettingsNow().waterBlend)
			return;
		// Odd parity writes kWATER_2 and reads kWATER_1, as WaterBlendStep.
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
		// The game's request clears kRAW_WATER too, but that already holds the water this frame drew.
		if (!history.Valid(key))
			ClearWaterHistory(previous);
		auto blend = WaterBlendStep();
		// A dropped blend wrote no history, so the next one must not read this frame's texture.
		blend.submitted = [&history, key] { history.Written(key); };
		StageScope({ std::move(blend) });
	}
}
