// The world's post chain and the menus' HDR effect. The game's part comes from the snapshot, read at Renderer::Begin (point A) and at
// RenderWorldPostProcess's place (point B). Pairs of ids are SE/AE.

#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/Hooks.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "EnginePorts/TonemapAnchor.h"
#include "Features/HDRDisplay.h"
#include "Features/PostProcessing.h"
#include "Features/ScreenshotFeature.h"
#include "Features/Upscaling.h"
#include "Features/VolumetricLighting/VolumetricLightingPasses.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "RenderGraph/Native/RenderScene.h"
#include "RenderGraph/Native/RenderThread.h"
#include "ShaderTools/LegacyGraphicsCompatibility.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Game.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	Frame::OneShot& NativePost::SaveShot()
	{
		static Frame::OneShot shot("the save screenshot's copy",
			[] { return FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGET::kSAVE_GAME_SCREENSHOT)).Version(); });
		return shot;
	}

	namespace NativePost
	{
		namespace
		{
			// The engine's constants.
			constexpr float kFilmicBias = 0.004f;
			constexpr float kFilmicA = 6.2f;
			constexpr float kFilmicB = 0.5f;
			constexpr float kFilmicC = 1.7f;
			constexpr float kFilmicD = 0.06f;
			constexpr float kFilmicPower = -2.2f;
			constexpr float kAdaptRate = 0.01f;
			constexpr float kBlurCameraRate = 0.01f;
			constexpr float kAdaptFrames = 30.0f;
			constexpr float kAdaptMaxStep = 1.0f / 6.0f;  // the engine's longest update (BSTimer's clamp after a load)
			constexpr float kBlurCentre = 7.0f;
			constexpr float kDofNoRange = -1.0e8f;
			// GRIDSIZE_X and GRIDSIZE_Y of ISBlurCS.hlsl for the depth of field.
			constexpr std::uint32_t kDofGridX = 480, kDofGridY = 270;
			constexpr float kGetHitTurn = 0.0017453278f;  // the double vision's angle from the timer (SE: / 3600 * 2 pi)
			constexpr float kGetHitRadius = 2.0f;         // get hit's blurs take radius 2's weights
			constexpr float kWorldMapTexel = 0.5f;        // the world map's texel row scale

			std::uintptr_t EffectAt(std::uint32_t a_slot)
			{
				auto* manager = RE::ImageSpaceManager::GetSingleton();
				return manager && a_slot < manager->effects.free_idx() ? reinterpret_cast<std::uintptr_t>(manager->effects[static_cast<std::uint16_t>(a_slot)]) : 0;
			}

			/** @brief A world frame without a camera is fatal. */
			const Snapshot::CameraView& MainCamera()
			{
				const auto& drawn = Snapshot::FrameCamera::View();
				if (!drawn.valid)
					RenderGraph::Fatal("ImageSpace", "post chain: the render frame has no main camera");
				return drawn;
			}

			/**
			* @brief Main::RenderWorld's camera test for the full-screen blur (inlined in AE 107142, SE 100424 calls it), once per render from the
			* snapshot's main camera. The camera moved when a part of its position, or of its rotation's diagonal, changed by more than
			* kBlurCameraRate of its last value, in the direction away from zero. A change towards zero does not count, as in the engine, so the
			* blur's strength matches. The engine runs the test only while a_gate holds, and its blur reads the result.
			*/
			void StepBlurCamera(const Snapshot::CameraView& a_camera, bool a_gate)
			{
				auto& r = R();
				if (!a_gate)
					return;
				const std::array<float, 3> position{ a_camera.position.x, a_camera.position.y, a_camera.position.z };
				const std::array<float, 3> rotation{ a_camera.rotation.entry[0][0], a_camera.rotation.entry[1][1], a_camera.rotation.entry[2][2] };
				bool moved = false;
				for (std::size_t i = 0; i < 3; ++i)
					moved = moved || (position[i] - r.blurPosition[i]) / r.blurPosition[i] > kBlurCameraRate || (rotation[i] - r.blurRotation[i]) / r.blurRotation[i] > kBlurCameraRate;
				r.blurMoved = moved;
				r.blurPosition = position;
				r.blurRotation = rotation;
			}

			/** @brief Where a param effect's constant ids land in PS b2. */
			struct RowTable
			{
				bool made = false;
				std::uint32_t count = 0;
				std::array<std::uint8_t, 64> offsets{};
			};

			/** @brief Read from the shader on first use. A shader with explicit rows (+0x1A0) has none. */
			const RowTable& TableOf(std::size_t a_effect)
			{
				static std::array<RowTable, kEffects.size()> tables{};
				auto& table = tables[a_effect];
				if (table.made)
					return table;
				const auto* shader = ShaderOf(a_effect);
				if (!shader)
					return table;
				const auto* base = reinterpret_cast<const std::byte*>(shader);
				table.made = true;
				if (*reinterpret_cast<const bool*>(base + 0x1A0))
					return table;
				const auto count = *reinterpret_cast<const std::uint32_t*>(base + 0x160);
				const auto* pixel = NativeSteps::PixelShaderOf(*shader);
				if (!pixel || count > table.offsets.size())
					RenderGraph::Fatal("ImageSpace", fmt::format("post chain: {} has no constant table CS can read", kEffects[a_effect].effectName));
				table.count = count;
				for (std::uint32_t id = 0; id < count; ++id)
					table.offsets[id] = static_cast<std::uint8_t>(pixel->constantTable[id]);
				return table;
			}

			/**
			* @brief The taps that the HDR effects' constructors write: ISHDRDownSample4's four (+-1 texel, weight 1/4) or ISHDRDownSample16's 4x4
			* grid (+-0.5 and +-1.5 texels, weight 1/16).
			*/
			void SetTaps(NativeSteps::Rows& a_rows, std::uint32_t a_first, bool a_sixteen)
			{
				if (!a_sixteen) {
					constexpr std::array<std::array<float, 2>, 4> kTaps{ { { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f } } };
					for (std::uint32_t t = 0; t < 4; ++t)
						SetId(a_rows, a_first + t, kTaps[t][0], kTaps[t][1], 0.25f);
					return;
				}
				for (std::uint32_t t = 0; t < 16; ++t)
					SetId(a_rows, a_first + t, static_cast<float>(t % 4) - 1.5f, static_cast<float>(t / 4) - 1.5f, 0.0625f);
			}

			/** @brief A downsample's rows: the flag, the input's texel size and the taps. */
			NativeStep Downsample(NativeStep a_step, float a_flag, bool a_sixteen = false)
			{
				const auto [w, h] = InputExtent(a_step.key, 0);
				SetId(a_step.rows, 0, a_flag);
				SetId(a_step.rows, 1, 1.0f / w, 1.0f / h);
				SetTaps(a_step.rows, 2, a_sixteen);
				return a_step;
			}

			struct Blur
			{
				std::int32_t radius = 0;  // the drawn blur's own
				float wanted = 0.0f;      // the radius asked for, which picks the weights
				float flag = 0.0f;        // x of the row before the taps
				float range = 0.0f;       // the framebuffer range
			};

			/**
			* @brief ImageSpaceEffectBlur::UpdateParams (AE 108558): the flag and range in row a_first - 1, then the taps, with x or y the offset and z
			* the weight. Each weight interpolates between the tables of radius - 1 and radius.
			*/
			void SetBlur(NativeSteps::Rows& a_rows, std::uint32_t a_first, const Blur& a_blur, bool a_vertical, float a_texel)
			{
				SetId(a_rows, a_first - 1, a_blur.flag, 0.0f, a_blur.range, 1.0f / a_blur.range);
				const float part = 1.0f - (static_cast<float>(a_blur.radius) - a_blur.wanted);
				const float fraction = part == 0.0f ? 1.0f : part;
				const auto high = (std::min)(a_blur.radius, 7);
				const auto low = (std::max)(a_blur.radius - 1, 1);
				const auto weight = [&](std::int32_t a_r, std::uint32_t a_tap) {
					return *reinterpret_cast<const float*>(G().blurWeights + a_r * 0xF0 + a_tap * 16);
				};
				const auto n = static_cast<std::uint32_t>(std::clamp(a_blur.radius, 0, 7));
				for (std::uint32_t i = 0; i < 2 * n + 1; ++i) {
					const auto tap = 7 - n + i;
					const float lowWeight = weight(low, tap);
					const float w = (weight(high, tap) - lowWeight) * fraction + lowWeight;
					const float offset = (static_cast<float>(tap) - kBlurCentre) * a_texel;
					SetId(a_rows, a_first + i, a_vertical ? 0.0f : offset, a_vertical ? offset : 0.0f, w);
				}
			}

			/** @brief ImageSpaceEffectHDR::UpdateParams, AE 107185. */
			void HdrParams(const ImageSpaceFrame& a_f, NativeSteps::Rows& a_tonemap, bool a_fade, NativeSteps::Rows* a_adapt)
			{
				if (a_fade)
					SetId(a_tonemap, 4, a_f.Mod(RE::ImageSpaceModData::kFadeR), a_f.Mod(RE::ImageSpaceModData::kFadeG), a_f.Mod(RE::ImageSpaceModData::kFadeB), a_f.Mod(RE::ImageSpaceModData::kFadeAmount));
				float white = 0.0f;
				if (!a_f.filmic) {
					const float scale = a_f.reinhardWhite * a_f.base.hdr.white;
					white = 1.0f / (scale * scale);
				} else {
					const float x = (std::max)(a_f.filmicWhite * a_f.base.hdr.white - kFilmicBias, 0.0f);
					white = std::pow(((x * kFilmicA + kFilmicB) * x) / ((x * kFilmicA + kFilmicC) * x + kFilmicD), kFilmicPower);
				}
				SetId(a_tonemap, 0, 0.0f);
				SetId(a_tonemap, 1, a_f.base.hdr.receiveBloomThreshold, white, a_f.filmic ? 1.0f : 0.0f, 0.0f);
				SetId(a_tonemap, 2, a_f.saturationBoost + a_f.base.cinematic.saturation, 0.0f, a_f.base.cinematic.contrast + a_f.contrastBoost, a_f.base.cinematic.brightness + a_f.brightnessBoost);
				SetId(a_tonemap, 3, a_f.base.tint.color.red, a_f.base.tint.color.green, a_f.base.tint.color.blue, a_f.base.tint.amount);
				if (!a_adapt)
					return;
				// The engine adapts by the frame's time (shader timer 1), or by fConstHDRAdaptTimerForMenu while a menu pauses the game. The render
				// thread can draw a snapshot more than once, so each render adapts by its own wall time.
				const float frameTime = Native::RenderThread::Running() ? (std::min)(Snapshot::Render().delta, kAdaptMaxStep) : a_f.frameTime;
				const float dt = (a_f.menu ? a_f.menuTimer : frameTime) * kAdaptFrames;
				const float speed = a_f.adaptSpeed * a_f.base.hdr.eyeAdaptSpeed;
				const float strong = std::pow((std::max)(1.0f - (kAdaptRate / (a_f.adaptStrength * a_f.base.hdr.eyeAdaptStrength)) * speed, 0.0f), dt);
				const float plain = std::pow((std::max)(1.0f - speed * kAdaptRate, 0.0f), dt);
				SetId(*a_adapt, 0, 0.0f);
				SetId(*a_adapt, 2, 0.0f, 0.0f, 1.0f - plain, 1.0f - strong);
			}

			/** @brief ImageSpaceEffectHDR::Render, AE 107183, for a build with a_levels luminance levels (at least one). Advances a_state. */
			std::vector<NativeStep> HdrSteps(const HdrPlace& a_place, const ImageSpaceFrame& a_f, PostState& a_state, std::uint32_t a_levels)
			{
				ZoneScopedN("CS.PostNative.HdrSteps");
				using E = Effects;
				std::vector<NativeStep> steps;
				const auto hdrStep = [&](E::ImageSpaceEffectEnum a_effect, std::uint32_t a_parity, std::uint32_t a_level = 0) {
					const auto step = *HdrStepOf(a_place, a_effect, a_parity, a_level, a_levels);
					return Step(step.key.scope, step.key.effect, step.key.variant, step.group);
				};
				const bool fade = a_f.Mod(RE::ImageSpaceModData::kFadeAmount) > 0.0f;
				const auto tonemapEffect = fade ? E::ISHDRTonemapBlendCinematicFade : E::ISHDRTonemapBlendCinematic;
				auto tonemap = hdrStep(tonemapEffect, 0);
				auto adaptRows = RowsOf(EffectIndex(E::ISHDRDownSample16LightAdapt));
				HdrParams(a_f, tonemap.rows, fade, &adaptRows);
				// UpdateParams clears the adaptation while it is off, and Render on the reset edge.
				if (a_f.adaptOff || a_state.resetPending) {
					a_state.adapted = false;
					a_state.resetPending = false;
				}
				steps.push_back(Downsample(hdrStep(E::ISHDRDownSample4, 0), 1.0f));
				a_state.lumParity = 1 - a_state.lumParity;
				const auto parity = static_cast<std::uint32_t>(a_state.lumParity);
				// Once a luminance is adapted, the light adaptation takes the last level's place.
				const std::uint32_t last = a_levels - 1;
				for (std::uint32_t level = 0; level < (a_state.adapted ? last : a_levels); ++level) {
					const auto effect = level == 0 ? E::ISHDRDownSample4RGB2Lum : E::ISHDRDownSample16Lum;
					steps.push_back(Downsample(hdrStep(effect, parity, level), 0.0f, level != 0));
				}
				if (a_state.adapted) {
					auto adapt = hdrStep(E::ISHDRDownSample16LightAdapt, parity, last);
					adapt.rows = adaptRows;
					const auto [w, h] = InputExtent(adapt.key, 0);
					SetId(adapt.rows, 3, 1.0f / w, 1.0f / h);
					SetId(adapt.rows, 0, 0.0f);
					SetTaps(adapt.rows, 4, true);
					steps.push_back(std::move(adapt));
				}
				a_state.adapted = true;
				// The bloom (ImageSpaceEffectBlur::UpdateParams). Post Processing's own replaces it.
				if (!globals::features::postProcessing.SkipsVanillaBloom()) {
					const auto r = static_cast<std::uint32_t>(std::clamp(static_cast<std::int32_t>(a_f.base.hdr.bloomBlurRadius) - 1, 0, 6));
					const float threshold = a_f.bloomBoost + a_f.base.hdr.bloomThreshold;
					// The HDR effect clears the blur effect's dynamic-viewport flag (+0x88) for its draw, so the row's flag is 1.
					const Blur values{ .radius = a_f.blurRadius[r], .wanted = static_cast<float>(r + 1), .flag = 1.0f, .range = a_f.range };
					auto bright = hdrStep(kBrightPasses[r], parity);
					auto blur = hdrStep(kBloomBlurs[r], 0);
					// Both blur by the texel of the blur's input.
					const auto [w, h] = InputExtent(blur.key, 0);
					if (a_f.blurBright[r])
						SetId(bright.rows, 0, threshold, a_f.base.hdr.bloomScale);
					SetBlur(bright.rows, a_f.blurBright[r] ? 2u : 1u, values, true, 1.0f / h);
					steps.push_back(std::move(bright));
					SetBlur(blur.rows, 1, values, false, 1.0f / w);
					steps.push_back(std::move(blur));
				}
				tonemap.key = HdrStepOf(a_place, tonemapEffect, parity)->key;
				steps.push_back(std::move(tonemap));
				return steps;
			}

			/**
			* @brief ISTemporalAA's six rows (AE 107276). a_reset goes in the one value the engine leaves zero: CS's shader then starts the history
			* from this frame.
			*/
			NativeSteps::Rows TaaRows(const ImageSpaceFrame& a_f, const Extent& a_output, bool a_reset)
			{
				auto rows = ExplicitRows(6);
				const auto [w, h] = a_output;
				const float jx = a_f.jitter[0], jy = a_f.jitter[1];
				const float sx = std::ceil(jx) <= 0.5f ? 1.0f : -1.0f;
				const float sy = std::ceil(jy) <= 0.5f ? 1.0f : -1.0f;
				const auto tent = [](float a_v) { return a_v < -0.5f || a_v > 0.5f ? 0.0f : 1.0f - (std::abs(a_v) + std::abs(a_v)); };
				const float x0 = jx * 0.5f * w, y0 = jy * 0.5f * h;
				const float k = a_f.taaK;
				const float ta = tent(x0 * k * 0.5f), tb = tent(k * y0 * 0.5f), tc = tent(k * (y0 + sy) * 0.5f), td = tent((x0 + sx) * k * 0.5f);
				const float sum = tb * ta + tc * ta + tb * td + tc * td;
				SetId(rows, 0, 1.0f / w, 1.0f / h, w * (1.0f / w), h * (1.0f / h));
				SetId(rows, 1, jx * 0.5f, jy * 0.5f, 0.0f, a_reset ? 1.0f : 0.0f);
				SetId(rows, 2, tb * ta / sum, tc * ta / sum, tb * td / sum, tc * td / sum);
				SetId(rows, 3, sx * (1.0f / w), sy * (1.0f / h));
				SetId(rows, 4, a_f.taaBlend[0], a_f.taaBlend[1], a_f.taaBlend[2], a_f.taaBlend[3]);
				SetId(rows, 5, a_f.cameraNear, a_f.cameraFar, a_f.menu ? 1.0f : 0.0f, a_f.taaThreshold);
				return rows;
			}

			/** @brief The targets RenderEndOfFrameEffects (AE 105674) picks. */
			struct EofRoute
			{
				std::vector<std::uint32_t> pre, ldr;  // the slots drawn before and after the tonemap, in order
				bool direct = false;
				std::int32_t hdrSource = 0, hdrOut = 0;
			};

			EofRoute RouteOf(const ImageSpaceFrame& a_f, std::int32_t a_source, std::int32_t a_final, std::int32_t a_spare)
			{
				EofRoute route;
				const auto active = [&](std::uint32_t a_slot) { return (a_f.slots >> a_slot & 1u) != 0; };
				const bool ldr = PostChain::Current().ldr;
				std::int32_t source = a_source, spare = a_spare;
				for (std::uint32_t slot = 0; slot < Slot::kCount; ++slot) {
					if (!active(slot))
						continue;
					if (ldr && Slot::AfterTonemap(slot)) {
						route.ldr.push_back(slot);
						continue;
					}
					route.pre.push_back(slot);
					std::swap(source, spare);
				}
				route.direct = !a_f.taa && route.ldr.empty();
				route.hdrSource = source;
				route.hdrOut = route.direct ? a_final : RE::RENDER_TARGET::kIMAGESPACE_TEMP_COPY;
				return route;
			}

			/** @brief TAA and the screenshot copy. */
			std::vector<NativeStep> EofTailSteps(const ImageSpaceFrame& a_f, const EofRoute& route)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				if (!route.direct && a_f.taa) {
					const auto history = Frame::Driver::Current().parity & 1u;
					const auto normals = EngineNormalsParity();
					const auto effect = a_f.taaWater ? E::ISTemporalAA_Water : E::ISTemporalAA;
					NativeStep taa{ .key = { WorldScope::Taa, effect, { .parity = history, .normals = normals } }, .group = ChainGroup::kTaa, .effect = EffectIndex(effect) };
					const auto output = OutputExtent(taa.key);
					taa.reset = R().taaHistory.Next({ static_cast<std::uint32_t>(output.first), static_cast<std::uint32_t>(output.second) }, globals::state->HistoryBreaks());
					taa.rows = TaaRows(a_f, output, taa.reset != nullptr);
					steps.push_back(std::move(taa));
				} else
					R().taaHistory.Stale();
				// The copy reads the final target, before the post-tonemap slots draw into it.
				if (a_f.screenshot)
					steps.push_back(Step(WorldScope::Screenshot, E::ISCopy, {}, ChainGroup::kScreenshot));
				return steps;
			}

			/** @brief Before AE 1.7.99 the engine leaves the shaders' selector float unset, so the rows take it from the parent effect's +0x88. */
			void SetLegacySelector(NativeStep& a_step, bool a_dynamic)
			{
				if (!LegacyGraphicsCompatibility::IsLegacyVersion())
					return;
				const auto translation = LegacyGraphicsCompatibility::GetLegacyImageSpaceSelectorTranslation(a_step.key.effect);
				if (!translation)
					return;
				// The float index is compared with the size in rows, so the radial blur's (index 7, two rows) is never set.
				if (translation->floatIndex >= a_step.rows.count)
					return;
				const auto id = static_cast<std::uint32_t>(translation->floatIndex / 4);
				const float value = LegacyGraphicsCompatibility::ResolveLegacyImageSpaceSelector(*translation, a_dynamic);
				std::memcpy(a_step.rows.bytes.data() + (a_step.rows.offsets[id] + translation->floatIndex % 4) * 4u, &value, 4);
			}

			/** @brief The effect's only step or its plain one, with every param row zero. */
			NativeStep SlotStep(std::uint32_t a_slot, bool a_ldr, Effects::ImageSpaceEffectEnum a_effect)
			{
				return Step(a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot, a_effect, {}, SlotGroup(a_slot, a_ldr));
			}

			/** @brief ImageSpaceEffectRefraction::UpdateParams, AE 107745: the manager's refraction tint. */
			NativeStep RefractionStep(const ImageSpaceFrame& a_f)
			{
				auto step = SlotStep(Slot::kRefraction, false, Effects::ISRefraction);
				const auto& tint = a_f.refractionTint;
				SetId(step.rows, 0, tint[0], tint[1], tint[2], tint[3]);
				// Without the world map's slot before it, the scene is still in kMAIN.
				if (!(a_f.slots >> Slot::kWorldMap & 1u))
					step.key.variant.direct = true;
				return step;
			}

			/** @brief The engine fills four rows at construction, from the display size. The shader reads only the first: one texel of the image. */
			NativeStep FxaaStep()
			{
				auto step = SlotStep(Slot::kFxaa, false, Effects::ISFXAA);
				const auto [w, h] = InputExtent(step.key, 0);
				SetId(step.rows, 0, 1.0f / w, 1.0f / h);
				SetLegacySelector(step, false);
				return step;
			}

			/** @brief ImageSpaceEffectRadialBlur::UpdateParams, AE 107752. */
			NativeStep RadialStep(const ImageSpaceFrame& a_f, bool a_ldr)
			{
				auto step = SlotStep(Slot::kRadialBlur, a_ldr, kEffects[static_cast<std::size_t>(a_f.radialEffect)].id);
				SetId(step.rows, 0, a_f.Mod(RE::ImageSpaceModData::kRadialBlurStrength), a_f.Mod(RE::ImageSpaceModData::kRadialBlurRampup), a_f.Mod(RE::ImageSpaceModData::kRadialBlurStart), a_f.Mod(RE::ImageSpaceModData::kRadialBlurRampdown));
				SetId(step.rows, 1, a_f.Mod(RE::ImageSpaceModData::kRadialBlurCenterX), a_f.Mod(RE::ImageSpaceModData::kRadialBlurCenterY), a_f.Mod(RE::ImageSpaceModData::kRadialBlurDownStart), 0.0f);
				SetLegacySelector(step, a_f.radialDynamic);
				return step;
			}

			NativeStep DofBlurStep(bool a_ldr, bool a_vertical)
			{
				using E = Effects;
				const auto effect = a_vertical ? E::ISDepthOfFieldBlurVCS : E::ISDepthOfFieldBlurHCS;
				NativeStep step{ .key = { a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot, effect }, .group = SlotGroup(Slot::kDepthOfField, a_ldr), .effect = EffectIndex(effect) };
				SetBlurCs(step, a_vertical, a_vertical ? kDofGridY : kDofGridX);
				return step;
			}

			/** @brief Whether the underwater data overrides the depth of field's param (mode 1). */
			bool DofOverride(const ImageSpaceFrame& a_f)
			{
				return a_f.underwater == 1 && a_f.underwaterData;
			}

			/** @brief ImageSpaceEffectDepthOfField::Render and UpdateParams, AE 107385 and 107388, underwater 107391. */
			std::vector<NativeStep> DofSteps(const ImageSpaceFrame& a_f, bool a_ldr)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				const auto& flags = a_f.dofSteps;
				const auto bitsOf = [](float a_mode) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(a_mode)); };
				// The underwater data's values when the player is under water (mode 2).
				const bool fromUnderwater = a_f.underwater == 2 && a_f.underwaterData;
				float strength = fromUnderwater ? a_f.underwaterDof[0] : a_f.Mod(RE::ImageSpaceModData::kDOFStrength);
				float distance = fromUnderwater ? a_f.underwaterDof[1] : a_f.Mod(RE::ImageSpaceModData::kDOFDistance);
				float range = fromUnderwater ? a_f.underwaterDof[2] : a_f.Mod(RE::ImageSpaceModData::kDOFRange);
				const auto bits = bitsOf(fromUnderwater ? a_f.underwaterDof[3] : a_f.Mod(RE::ImageSpaceModData::kDOFMode));
				const auto form = static_cast<std::uint32_t>(bits & 3u);
				const float notDistant = form > 1 ? 0.0f : 1.0f;
				const float noBlurFar = (bits & 1u) ? 0.0f : 1.0f;
				float sky = (bits & 4u) ? 1.0f : 0.0f;
				float scale = kDofNoRange, offset = kDofNoRange;
				if ((bits & 0x80u) && a_f.underwater != 1) {
					// The custom range from the INI (415136 to 415142).
					const auto& c = a_f.dofCustom;
					scale = 1.0f / ((c[1] - c[0]) + kDofEpsilon);
					offset = c[0] * scale;
					strength = c[6] * c[4];
					sky = c[5] * c[6];
					distance = c[3];
					range = c[2];
				}
				const bool override = DofOverride(a_f);
				E::ImageSpaceEffectEnum entry2 = flags[3] ? (form == 2 ? E::ISDistantBlurFogged : E::ISDepthOfFieldFogged) :
				                                 flags[4] ? (form == 2 ? E::ISDistantBlurMaskedFogged : E::ISDepthOfFieldMaskedFogged) :
				                                            (form == 2 ? E::ISDistantBlur : E::ISDepthOfField);
				const auto underwaterBits = bitsOf(a_f.underwaterDof[3]);
				if (override)
					entry2 = (underwaterBits & 3u) == 2 ? E::ISDistantBlurMaskedFogged : E::ISDepthOfFieldMaskedFogged;
				const std::array<E::ImageSpaceEffectEnum, 3> composites{ entry2, E::ISDepthOfFieldFogged, E::ISDepthOfFieldMaskedFogged };
				const auto& fog = a_f.underwaterFog;
				if (flags[0]) {
					// The source's texel size and the four taps of the downsample's Setup (AE 391299). The underwater override skips them.
					steps.push_back(Downsample(SlotStep(Slot::kDepthOfField, a_ldr, E::ISHDRDownSample4), 1.0f));
				}
				if (flags[1]) {
					// With bDOFBilateralBlur:Display off, the game blurs with pixel shaders. CS always uses the compute form.
					steps.push_back(DofBlurStep(a_ldr, false));
					steps.push_back(DofBlurStep(a_ldr, true));
				}
				for (std::uint32_t k = 2; k < 5; ++k) {
					if (!flags[k])
						continue;
					auto step = SlotStep(Slot::kDepthOfField, a_ldr, composites[k - 2]);
					const auto [w, h] = OutputExtent(step.key);
					SetId(step.rows, 0, 1.0f / w, 1.0f / h);
					SetId(step.rows, 1, range, distance, a_f.cameraNear, a_f.cameraFar);
					SetId(step.rows, 2, strength, notDistant, noBlurFar, sky);
					SetId(step.rows, 3, a_f.dofNear, a_f.dofFar, scale, offset);
					if (override) {
						const auto& u = a_f.underwaterDof;
						SetId(step.rows, 4, fog[0], fog[1], fog[2], fog[3]);
						SetId(step.rows, 5, fog[4], fog[5], fog[6], 0.0f);
						SetId(step.rows, 6, u[2], u[1], a_f.cameraNear, a_f.cameraFar);
						SetId(step.rows, 7, u[0], (underwaterBits & 3u) > 1 ? 0.0f : 1.0f, (underwaterBits & 1u) ? 0.0f : 1.0f, (underwaterBits & 4u) ? 1.0f : 0.0f);
					} else if (flags[3]) {
						SetId(step.rows, 4, fog[0], fog[1], fog[2], fog[3]);
						SetId(step.rows, 5, fog[4], fog[5], fog[6], 0.0f);
					}
					SetLegacySelector(step, a_f.dofDynamic);
					steps.push_back(std::move(step));
				}
				return steps;
			}

			/**
			* @brief One draw of effects 9 to 15 (ImageSpaceEffectBlur::UpdateParams, AE 108558) at radius index a_r, its weights interpolated by its
			* parent's radius (AE 415421). The first draw takes the vertical taps, the second the horizontal ones. Row 0's x is 0 with the blur's
			* flag (+0x88).
			*/
			NativeStep SlotBlurStep(const ImageSpaceFrame& a_f, std::uint32_t a_slot, bool a_ldr, std::uint32_t a_r, float a_wanted, bool a_dynamic,
				bool a_vertical, std::uint32_t a_occurrence)
			{
				const auto effect = SlotBlurOf(a_r);
				auto step = Step(a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot, effect, { .index = a_occurrence, .slot = a_slot },
					SlotGroup(a_slot, a_ldr));
				const auto [w, h] = InputExtent(step.key, 0);
				SetBlur(step.rows, 1, { .radius = a_f.slotBlurRadius[a_r], .wanted = a_wanted, .flag = a_dynamic ? 0.0f : 1.0f, .range = a_f.range }, a_vertical,
					a_vertical ? 1.0f / h : 1.0f / w);
				return step;
			}

			/** @brief Manager +0x128 rounded away from zero, at least 2 while the camera moved. */
			std::int32_t FullBlurDrawnRadius(const ImageSpaceFrame& a_f)
			{
				const float amount = a_f.Mod(RE::ImageSpaceModData::kBlurRadius);
				auto radius = static_cast<std::int32_t>(amount);
				if (radius != INT32_MIN && static_cast<float>(radius) != amount && !std::signbit(amount))
					++radius;
				if (a_f.fullBlurAtLeast2 && radius < 2)
					radius = 2;
				return radius;
			}

			/**
			* @brief ImageSpaceEffectFullScreenBlur::Render and UpdateParams, AE 108563 and 108564. The upsample blends over the image below an
			* amount of 1. CS draws in place, so the engine's copy of the input has no step. The blurs take the effect's flag and the upsample's
			* row 0 x is 1, as Skyrim 1.7 draws it; CS's blur shaders follow that version on every runtime.
			*/
			std::vector<NativeStep> FullBlurSteps(const ImageSpaceFrame& a_f, bool a_ldr)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				const auto scope = a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot;
				const auto group = SlotGroup(Slot::kFullScreenBlur, a_ldr);
				const float amount = a_f.Mod(RE::ImageSpaceModData::kBlurRadius);
				steps.push_back(Downsample(Step(scope, E::ISHDRDownSample4, { .slot = Slot::kFullScreenBlur }, group), 0.0f));
				if (const auto radius = FullBlurDrawnRadius(a_f); radius >= 1 && radius <= 7) {
					const auto r = static_cast<std::uint32_t>(radius - 1);
					steps.push_back(SlotBlurStep(a_f, Slot::kFullScreenBlur, a_ldr, r, amount, a_f.fullBlurDynamic, true, 0));
					steps.push_back(SlotBlurStep(a_f, Slot::kFullScreenBlur, a_ldr, r, amount, a_f.fullBlurDynamic, false, 1));
				}
				{
					const bool blended = amount < 1.0f;
					auto up = Step(scope, E::ISHDRDownSample4, { .index = 1, .slot = Slot::kFullScreenBlur, .blended = blended }, group);
					const auto [w, h] = OutputExtent(up.key);
					SetId(up.rows, 0, 1.0f);
					SetId(up.rows, 1, 1.0f / w, 1.0f / h, (std::min)(amount, 1.0f), 0.0f);
					SetTaps(up.rows, 2, false);
					steps.push_back(std::move(up));
				}
				return steps;
			}

			/**
			* @brief ImageSpaceEffectGetHit::UpdateParams, AE 108553: the copy, the blur of radius index 1 twice, and the double vision over the
			* image.
			*/
			std::vector<NativeStep> GetHitSteps(const ImageSpaceFrame& a_f, bool a_ldr)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				const auto scope = a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot;
				const auto group = SlotGroup(Slot::kGetHit, a_ldr);
				steps.push_back(Step(scope, E::ISCopy, { .slot = Slot::kGetHit }, group));
				for (std::uint32_t k = 0; k < 4; ++k)
					steps.push_back(SlotBlurStep(a_f, Slot::kGetHit, a_ldr, 1, kGetHitRadius, a_f.getHitDynamic, k % 2 == 0, k));
				auto vision = Step(scope, E::ISDoubleVision, { .slot = Slot::kGetHit }, group);
				const float strength = a_f.Mod(RE::ImageSpaceModData::kDoubleVisionStrength);
				const float angle = a_f.timer * kGetHitTurn;
				SetId(vision.rows, 0, 0.0f, 0.0f, a_f.getHitScale * a_f.getHitAmount, a_f.getHitAmount);
				SetId(vision.rows, 1, std::sin(angle) * strength, std::cos(angle) * strength, 1.0f, 1.0f);
				SetLegacySelector(vision, a_f.getHitDynamic);
				steps.push_back(std::move(vision));
				return steps;
			}

			/**
			* @brief ImageSpaceEffectWorldMap::UpdateParams, AE 107802: the far blur from the camera's near and far, MapMenu's blur row, and half a
			* texel of the destination.
			*/
			NativeStep WorldMapStep(const ImageSpaceFrame& a_f)
			{
				auto step = SlotStep(Slot::kWorldMap, false, kEffects[static_cast<std::size_t>(a_f.worldMapEffect)].id);
				SetId(step.rows, 0, kDofNoRange, a_f.cameraNear, a_f.cameraFar - a_f.cameraNear, a_f.cameraFar * a_f.cameraNear);
				const auto& dof = a_f.worldMapDof;
				SetId(step.rows, 1, dof[0], dof[1], dof[2], dof[3]);
				const auto [w, h] = OutputExtent(step.key);
				SetId(step.rows, 2, kWorldMapTexel / w, kWorldMapTexel / h);
				SetLegacySelector(step, a_f.worldMapDynamic);
				return step;
			}

			/** @brief Why CS has no steps for an active slot this frame, or null. */
			const char* SlotGap(const ImageSpaceFrame& a_f, std::uint32_t a_slot)
			{
				const auto& flags = a_f.dofSteps;
				switch (a_slot) {
				case Slot::kWorldMap:
					return a_f.worldMapEffect < 0 ? "the world map's shader is not one CS covers" : nullptr;
				case Slot::kDepthOfField:
					{
						// UpdateParams writes only the param of the composite its flags pick. The others hold an earlier frame's values.
						const std::uint32_t written = flags[3] ? 3u : flags[4] ? 4u :
						                                                         2u;
						for (std::uint32_t k = 2; k < 5; ++k)
							if (flags[k] && (k != written || (DofOverride(a_f) && k != 4)))
								return "the depth of field draws a composite whose parameters this frame did not set";
					}
					return nullptr;
				case Slot::kUnused:
					return "the slot has no effect";
				case Slot::kRadialBlur:
					return a_f.radialEffect < 0 ? "the radial blur's shader is not one CS covers" : nullptr;
				default:
					return nullptr;
				}
			}

			/** @brief Only for a slot without a SlotGap. */
			std::vector<NativeStep> SlotSteps(const ImageSpaceFrame& a_f, std::uint32_t a_slot, bool a_ldr)
			{
				switch (a_slot) {
				case Slot::kWorldMap:
					return { WorldMapStep(a_f) };
				case Slot::kRefraction:
					return { RefractionStep(a_f) };
				case Slot::kFxaa:
					return { FxaaStep() };
				case Slot::kDepthOfField:
					return DofSteps(a_f, a_ldr);
				case Slot::kRadialBlur:
					return { RadialStep(a_f, a_ldr) };
				case Slot::kFullScreenBlur:
					return FullBlurSteps(a_f, a_ldr);
				case Slot::kGetHit:
					return GetHitSteps(a_f, a_ldr);
				default:
					return {};
				}
			}

			/** @brief Whether a step is of WorldSteps.cpp, not the post chain. */
			bool WorldStepKey(const StepKey& a_key)
			{
				using W = WorldScope;
				const auto scope = a_key.scope;
				return scope == W::Reflections || scope == W::Ssao || scope == W::Snow || scope == W::SsaoComposite || scope == W::WaterBlend;
			}

			/** @brief The luminance levels of the HDR build the frame holds, or 0. */
			std::uint32_t HeldLevels()
			{
				const auto held = Chain().group.Held(1);
				return held ? held->key.levels : 0u;
			}

			/**
			* @brief Applies a_override as ImageSpaceManager's clear, copy and finish do (AE 105687, 107113, 107114, 105690, 107115), in their float
			* operations. The radial blur keeps a_data's values, which the HDR effect does not read.
			*/
			void MenuData(const MenuOverride& a_override, GameInputs& a_data)
			{
				static_assert(sizeof(MenuOverride) == sizeof(a_data.base));
				std::memcpy(static_cast<void*>(&a_data.base), a_override.data(), sizeof(a_data.base));
				// The copy multiplies the tint's colour by its amount, and the finish divides a positive one out again.
				auto& [amount, colour] = a_data.base.tint;
				colour.red *= amount;
				colour.green *= amount;
				colour.blue *= amount;
				if (0.0f < amount) {
					const float inverse = 1.0f / amount;
					colour.red *= inverse;
					colour.green *= inverse;
					colour.blue *= inverse;
				}
				// The modifiers' depth of field is the base's.
				std::fill_n(a_data.mod.begin(), RE::ImageSpaceModData::kRadialBlurStrength + 1, 0.0f);
				static_assert(sizeof(a_data.base.depthOfField) == (RE::ImageSpaceModData::kDOFMode - RE::ImageSpaceModData::kDOFStrength + 1) * sizeof(float));
				std::memcpy(&a_data.mod[RE::ImageSpaceModData::kDOFStrength], &a_data.base.depthOfField, sizeof(a_data.base.depthOfField));
			}

			/** @brief The world's HDR steps on a_data, with the adaptation reset (AE 107184). */
			std::vector<NativeStep> MenuHdrSteps(const ImageSpaceFrame& a_frame, PostState& a_state, std::int32_t a_source, std::int32_t a_final, std::uint32_t a_levels)
			{
				a_state.adapted = false;
				a_state.resetPending = false;
				// The menu render sets the framebuffer range to 1 (AE 52727: 414582 and 414583), which the bloom blur reads.
				auto frame = a_frame;
				frame.range = 1.0f;
				return HdrSteps({ .menu = true, .source = a_source, .final = a_final }, frame, a_state, a_levels);
			}

			void StageMenu(const NativeStep& a_step)
			{
				StageMenuKey(a_step.key, { .rows = a_step.rows });
			}

			/** @brief Manager +0x60, which the slots ping-pong with. */
			std::int32_t SpareTarget()
			{
				return Field<std::int32_t>(ManagerBase(), 0x60);
			}

			/** @brief As the engine's effects leave it after a blended draw. */
			void ResetAlphaBlend()
			{
				auto& shadow = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
				if (shadow.alphaBlendMode != 0) {
					shadow.alphaBlendMode = 0;
					shadow.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
				}
			}

			/** @brief Stages a slot's steps, then sets the state that its Render leaves for later slots and frames. */
			void RunSlot(std::uint32_t a_slot, bool a_ldr)
			{
				auto& r = R();
				ZoneScopedN("CS.PostNative.SlotEffect");
				const auto steps = SlotSteps(r.frame, a_slot, a_ldr);
				for (const auto& step : steps)
					Stage(step);
				// The full-screen blur sets alpha blend mode 1 around its blended upsample and leaves mode 0.
				if (a_slot == Slot::kFullScreenBlur && r.frame.Mod(RE::ImageSpaceModData::kBlurRadius) < 1.0f)
					ResetAlphaBlend();
				if (a_slot == Slot::kRefraction)
					PostChain::ClearRefractionDrawn();
			}
		}

		const Globals& G()
		{
			static const Globals globals;
			return globals;
		}

		Runtime& R()
		{
			static Runtime runtime;
			return runtime;
		}

		PostState& WorldState()
		{
			auto& r = R();
			if (const auto lost = r.stagedHdr.Lost())
				std::tie(r.state, r.adaptResets) = *lost;
			return r.state;
		}

		std::uintptr_t ManagerBase()
		{
			return reinterpret_cast<std::uintptr_t>(RE::ImageSpaceManager::GetSingleton());
		}

		void ReadGameA(GameInputs& a_in)
		{
			const auto& g = G();
			const auto base = reinterpret_cast<std::uintptr_t>(CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton()));
			if (!base)
				return;
			const auto* data = reinterpret_cast<const RE::ImageSpaceData*>(base + kData);
			static_cast<RE::ImageSpaceBaseData&>(a_in.base) = data->baseData;
			std::memcpy(a_in.mod.data(), data->modData.data, sizeof(a_in.mod));
			a_in.filmic = *g.filmic;
			a_in.worldMap = *g.worldMap;
			a_in.adaptOff = *g.adaptOff;
			auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
			a_in.menu = ui && ui->numPausesGame != 0;
			a_in.reinhardWhite = *g.reinhardWhite;
			a_in.filmicWhite = *g.filmicWhite;
			a_in.saturationBoost = *g.saturationBoost;
			a_in.brightnessBoost = a_in.worldMap ? *g.brightnessBoostMap : *g.brightnessBoost;
			a_in.contrastBoost = a_in.worldMap ? *g.contrastBoostMap : *g.contrastBoost;
			a_in.adaptSpeed = *g.adaptSpeed;
			a_in.adaptStrength = *g.adaptStrength;
			a_in.bloomBoost = a_in.worldMap ? *g.bloomBoostMap : *g.bloomBoost;
			a_in.frameTime = *g.frameTime;
			a_in.menuTimer = *g.menuTimer;
			a_in.range = *g.range;
			for (std::uint32_t r7 = 0; r7 < 7; ++r7) {
				const auto blur = EffectAt(Slot::kFirstBloomBlur + r7);
				a_in.blurRadius[r7] = blur ? Field<std::int32_t>(blur, 0x90) : 0;
				a_in.blurBright[r7] = blur && Field<bool>(blur, 0x94);
			}
			a_in.hdr = *g.hdr;
			a_in.eof = *g.eof;
			a_in.usesLdr = Field<bool>(base, 0x210);
			if (const auto sil = Field<std::uintptr_t>(base, 0x1d8))
				a_in.sil = Field<bool>(sil, 0x10);
			if (const auto iblf = Field<std::uintptr_t>(base, 0x180))
				a_in.iblf = Field<bool>(iblf, 0x30);
			if (const auto taa = Field<std::uintptr_t>(base, 0x1f0))
				a_in.taaWater = Field<bool>(taa, 0x38);
			a_in.taaK = *g.taaK;
			std::memcpy(a_in.taaBlend.data(), g.taaBlend, sizeof(a_in.taaBlend));
			a_in.taaThreshold = *g.taaThreshold;
			a_in.read = true;
		}

		void ReadGameB(GameInputs& a_in)
		{
			const auto& g = G();
			const auto base = reinterpret_cast<std::uintptr_t>(CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton()));
			if (!base)
				return;
			// The slots' IsActive read only game state (the ImageSpace data, the effects' enabled flags, the underwater state), except
			// refraction's, which reads the flags its geometry sets while the frame draws (ReadB).
			a_in.gameSlots = 0;
			if (a_in.eof)
				for (std::uint32_t slot = 0; slot < Slot::kCount; ++slot) {
					auto* effect = reinterpret_cast<RE::ImageSpaceEffect*>(EffectAt(slot));
					if (slot != Slot::kRefraction && effect && effect->IsActive())
						a_in.gameSlots |= static_cast<std::uint8_t>(1u << slot);
				}
			a_in.screenshot = Field<bool>(base, 0x211);
			a_in.frameCounter = *g.frameCounter;
			std::memcpy(a_in.refractionTint.data(), reinterpret_cast<const void*>(base + 0x98), sizeof(a_in.refractionTint));
			a_in.dofSteps = {};
			if (const auto dof = EffectAt(Slot::kDepthOfField))
				if (const auto* steps = Field<const bool*>(dof, 0x98))
					std::memcpy(a_in.dofSteps.data(), steps, sizeof(a_in.dofSteps));
			a_in.underwater = *g.underwater;
			const auto underwater = Field<std::uintptr_t>(base, 0xb8);
			a_in.underwaterData = underwater != 0;
			a_in.underwaterDof = {};
			if (underwater)
				std::memcpy(a_in.underwaterDof.data(), reinterpret_cast<const void*>(underwater + 0x40), sizeof(a_in.underwaterDof));
			for (std::size_t i = 0; i < 7; ++i) {
				a_in.underwaterFog[i] = *g.underwaterFog[i];
				a_in.dofCustom[i] = *g.dofCustom[i];
			}
			a_in.dofDynamic = EffectAt(Slot::kDepthOfField) && Field<bool>(EffectAt(Slot::kDepthOfField), 0x88);
			a_in.radialDynamic = EffectAt(Slot::kRadialBlur) && Field<bool>(EffectAt(Slot::kRadialBlur), 0x88);
			// Not EffectOf: the render thread fills its table.
			const auto effectAmong = [](std::initializer_list<Effects::ImageSpaceEffectEnum> a_effects, const RE::ImageSpaceEffect* a_drawn) {
				for (const auto effect : a_effects)
					if (ManagerShader(effect) == a_drawn)
						return EffectIndexOf(effect);
				return -1;
			};
			// Setup picks the radial blur's shader by quality (AE 107750).
			a_in.radialEffect = -1;
			if (const auto radial = EffectAt(Slot::kRadialBlur))
				if (const auto* list = Field<RE::ImageSpaceEffect* const*>(radial, 0x18); list && list[0])
					a_in.radialEffect = effectAmong({ Effects::ISRadialBlur, Effects::ISRadialBlurMedium, Effects::ISRadialBlurHigh }, list[0]);
			// Setup picks the world map's shader with or without the sky blur (AE 107801).
			a_in.worldMapEffect = -1;
			if (const auto map = EffectAt(Slot::kWorldMap)) {
				if (const auto* list = Field<RE::ImageSpaceEffect* const*>(map, 0x18); list && list[0])
					a_in.worldMapEffect = effectAmong({ Effects::ISWorldMap, Effects::ISWorldMapNoSkyBlur }, list[0]);
				a_in.worldMapDynamic = Field<bool>(map, 0x88);
			}
			std::memcpy(a_in.worldMapDof.data(), g.worldMapDof, sizeof(a_in.worldMapDof));
			// The full-screen blur and get hit. Their blurs hold the radius (+0x90).
			for (std::uint32_t r = 0; r < 7; ++r)
				if (const auto blur = EffectAt(Slot::kFirstBlur + r))
					a_in.slotBlurRadius[r] = Field<std::int32_t>(blur, 0x90);
			if (const auto full = EffectAt(Slot::kFullScreenBlur))
				a_in.fullBlurDynamic = Field<bool>(full, 0x88);
			a_in.getHitDynamic = EffectAt(Slot::kGetHit) && Field<bool>(EffectAt(Slot::kGetHit), 0x88);
			a_in.getHitScale = *g.getHitScale;
			a_in.getHitAmount = *g.getHitAmount;
			a_in.timer = *g.timer;
		}

		const Block* NativeBlock()
		{
			return Snapshot::CurrentBlock<Block>();
		}

		void ReadA()
		{
			ZoneScopedN("CS.PostNative.ReadA");
			auto& r = R();
			auto& f = r.frame;
			f = {};
			const auto base = ManagerBase();
			if (!base)
				return;
			const auto* block = NativeBlock();
			if (!block)
				return;
			static_cast<GameInputs&>(f) = block->inputs;
			if (!f.read)
				return;
			// Resets come from the snapshot's count (RunHdr), not the engine's flag.
			r.state.resetPending = false;
			f.screenshot = SaveScreenshotDue();
		}

		void ReadB()
		{
			ZoneScopedN("CS.PostNative.ReadB");
			auto& f = R().frame;
			const auto base = ManagerBase();
			f.readB = false;
			if (!f.read || !base)
				return;
			const auto* block = NativeBlock();
			if (!block)
				return;
			f.slots = f.gameSlots;
			// The answer of the frame's description: the setting behind it can change after Begin.
			if (!(PostChain::Current().slots & PostChain::kDepthOfFieldSlot))
				f.slots &= static_cast<std::uint8_t>(~PostChain::kDepthOfFieldSlot);
			if (f.eof && PostChain::RefractionDrawn())
				f.slots |= 1u << Slot::kRefraction;
			f.vlColour = VolumetricLightingPasses::NativeColour();
			const auto& frustum = MainCamera().frustum;
			f.cameraNear = frustum.fNear;
			f.cameraFar = frustum.fFar;
			f.jitter = Snapshot::FrameCamera::Jitter();
			// The driver took the camera's near and far in its game half.
			if (const auto& prepared = Native::Scene::Current(); prepared.valid && prepared.dofCamera) {
				f.dofNear = prepared.dofNear;
				f.dofFar = prepared.dofFar;
			}
			// The full-screen blur (AE 108563) has a radius of at least 2 while Main::RenderWorld sees the camera move.
			const auto& r = R();
			const bool gate = block->world.blurCameraGate;
			StepBlurCamera(MainCamera(), gate);
			f.fullBlurAtLeast2 = r.blurMoved && gate;
			f.readB = true;
		}

		NativeSteps::Rows RowsOf(std::size_t a_effect)
		{
			NativeSteps::Rows rows;
			const auto& table = TableOf(a_effect);
			rows.count = table.count;
			for (std::uint32_t id = 0; id < table.count; ++id) {
				rows.offsets[id] = table.offsets[id];
				rows.size = (std::max)(rows.size, ((table.offsets[id] + 4u) * 4u + 15u) & ~15u);
			}
			return rows;
		}

		NativeSteps::Rows ExplicitRows(std::uint32_t a_count)
		{
			NativeSteps::Rows rows;
			rows.count = a_count;
			for (std::uint32_t row = 0; row < a_count; ++row)
				rows.offsets[row] = static_cast<std::uint8_t>(row * 4);
			rows.size = a_count * 16;
			return rows;
		}

		void SetId(NativeSteps::Rows& a_rows, std::uint32_t a_id, float a_x, float a_y, float a_z, float a_w)
		{
			if (a_id >= a_rows.count)
				return;
			const float values[4]{ a_x, a_y, a_z, a_w };
			std::memcpy(a_rows.bytes.data() + a_rows.offsets[a_id] * 4u, values, 16);
		}

		std::size_t EffectIndex(Effects::ImageSpaceEffectEnum a_effect)
		{
			const auto index = EffectIndexOf(a_effect);
			if (index < 0)
				RenderGraph::Fatal("ImageSpace", "post chain: an effect it stages is not covered");
			return static_cast<std::size_t>(index);
		}

		NativeStep Step(WorldScope a_scope, Effects::ImageSpaceEffectEnum a_effect, const StepVariant& a_variant, std::uint8_t a_group)
		{
			NativeStep step{ .key = { a_scope, a_effect, a_variant }, .group = a_group, .effect = EffectIndex(a_effect) };
			step.rows = RowsOf(step.effect);
			return step;
		}

		namespace
		{
			template <class Fn>
			Extent ExtentIn(const StepKey& a_key, Fn&& a_extent)
			{
				if (WorldStepKey(a_key))
					return a_extent(World().group);
				if (a_key.scope == WorldScope::MenuHdr || a_key.scope == WorldScope::MenuCopy)
					return a_extent(Menu().group);
				return a_extent(Chain().group);
			}
		}

		Extent InputExtent(const StepKey& a_key, std::uint32_t a_slot)
		{
			return ExtentIn(a_key, [&](const auto& a_group) { return a_group.InputExtent(a_key, a_slot); });
		}

		Extent OutputExtent(const StepKey& a_key)
		{
			return ExtentIn(a_key, [&](const auto& a_group) { return a_group.OutputExtent(a_key); });
		}

		void SetBlurCs(NativeStep& a_step, bool a_vertical, std::uint32_t a_grid)
		{
			const auto [w, h] = InputExtent(a_step.key, 0);
			const auto [ow, oh] = OutputExtent(a_step.key);
			a_step.rows = ExplicitRows(2);
			SetId(a_step.rows, 0, 1.0f / ow, 1.0f / oh);
			SetId(a_step.rows, 1, (w - 1.0f) / w, (h - 1.0f) / h);
			// One group per line along the blur, and per GRIDSIZE texels across it.
			const auto x = static_cast<std::uint32_t>(w), y = static_cast<std::uint32_t>(h);
			a_step.groups = a_vertical ? std::array<std::uint32_t, 3>{ x, (y + a_grid - 1) / a_grid, 1 } : std::array<std::uint32_t, 3>{ (x + a_grid - 1) / a_grid, y, 1 };
		}

		std::vector<NativeStep> CompositeSteps(const ImageSpaceFrame& a_f)
		{
			std::vector<NativeStep> steps;
			if (!a_f.volumetric)
				return steps;
			auto vl = Step(WorldScope::Composite, Effects::ISCompositeVolumetricLighting, { .parity = a_f.vlParity }, ChainGroup::kComposite);
			// An explicit setter (AE 108775 and its forms) copies one row.
			vl.rows = ExplicitRows(1);
			SetId(vl.rows, 0, a_f.vlColour[0], a_f.vlColour[1], a_f.vlColour[2], 1.0f);
			steps.push_back(std::move(vl));
			return steps;
		}

		bool Stage(const NativeStep& a_step)
		{
			ZoneScopedN("CS.PostNative.Stage");
			const StepInput input{ .rows = a_step.rows, .groups = a_step.groups, .submitted = a_step.submitted };
			return WorldStepKey(a_step.key) ? StageWorldKey(a_step.key, a_step.effect, input) : StageChainKey(a_step.key, a_step.group, a_step.effect, input);
		}

		void KeepTargets(std::int32_t a_target)
		{
			auto& shadow = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
			bool changed = false;
			for (std::uint32_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
				const auto want = i == 0 && a_target >= 0 ? static_cast<RE::RENDER_TARGET>(a_target) : RE::RENDER_TARGET::kNONE;
				changed |= shadow.renderTargets[i] != want || shadow.setRenderTargetMode[i] != RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
				shadow.renderTargets[i] = want;
				shadow.setRenderTargetMode[i] = RE::BSGraphics::SetRenderTargetMode::SRTM_NO_CLEAR;
			}
			if (shadow.depthStencil != static_cast<std::uint32_t>(-1)) {
				shadow.depthStencil = static_cast<std::uint32_t>(-1);
				changed = true;
			}
			if (changed) {
				shadow.cubeMapRenderTarget = static_cast<std::uint32_t>(-1);
				shadow.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
			}
		}

		void RunHdr(std::int32_t a_output)
		{
			ZoneScopedN("CS.PostNative.Hdr");
			auto& r = R();
			if (Usable() && PostChain::LuminanceLevels() != RaisedShape().luminanceLevels)
				RaiseShape("ImageSpace: the HDR effect's luminance chain changed");
			const auto levels = HeldLevels();
			if (levels == 0) {
				Frame::Driver::NoteStepLag(Frame::SegmentId::Ui, Chain().group.Id(1), "the HDR effect");
				return;
			}
			auto& state = WorldState();
			const std::pair before{ state, r.adaptResets };
			// The first HDR effect after the count moved resets, however often a snapshot renders and whatever frames without the effect came
			// between.
			if (const auto* block = NativeBlock(); block && block->adaptResets != r.adaptResets) {
				state.resetPending = true;
				r.adaptResets = block->adaptResets;
			}
			EnterScope();
			auto steps = HdrSteps({}, r.frame, state, levels);
			steps.back().submitted = r.stagedHdr.Submitted();
			r.stagedHdr.Keep(before);
			for (const auto& step : steps)
				Stage(step);
			LeaveScope();
			KeepTargets(a_output);
		}

		bool HasFrame(std::string_view a_what)
		{
			const auto& f = R().frame;
			const char* why = !f.read                     ? "the frame has no ImageSpace inputs from the game" :
			                  !f.readB                    ? "the frame's inputs at the post chain's start were not read" :
			                  !Chain().group.Registered() ? "the post chain's steps are not registered" :
			                                                nullptr;
			if (why)
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Ui, fmt::format("{}: {}; nothing is drawn", a_what, why));
			return !why;
		}

		/** @brief The engine's indirect lighting and image-based lens flares have no steps: either one on is an error. */
		void RunComposites()
		{
			auto& r = R();
			if (!HasFrame("the pre-tonemap composites"))
				return;
			if (r.frame.sil || r.frame.iblf)
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Ui,
					fmt::format("{} on, which CS does not draw", r.frame.sil ? "the engine's screen-space indirect lighting (SIL) is" :
																			   "the engine's image-based lens flares (ToggleIBLF) are"));
			StageScope(CompositeSteps(r.frame));
			// The composite (AE 107213) unbinds its target and resets the blend mode.
			KeepTargets(-1);
			ResetAlphaBlend();
		}

		void RunNativeBody(std::uint32_t a_target)
		{
			ZoneScopedN("CS.PostNative.Body");
			auto& r = R();
			if (r.frame.readB) {
				const auto vl = VolumetricLightingPasses::Get().Run();
				r.frame.volumetric = vl.drawn;
				r.frame.vlParity = vl.parity;
			}
			// The flares and the composites run in one batch.
			EnterScope();
			{
				ZoneScopedN("CS.PostNative.LensFlares");
				RunLensFlares();
			}
			RunComposites();
			LeaveScope();
			const auto endOfFrame = [&] { PostChain::RunEndOfFrame(RE::RENDER_TARGET::kMAIN, static_cast<std::int32_t>(a_target)); };
			if (globals::features::upscaling.loaded)
				Upscaling::AroundEndOfFrame(endOfFrame);
			else {
				endOfFrame();
				globals::features::screenshotFeature.SnapshotCleanSceneOnGraph();
			}
		}
	}

	bool MenuSceneHdr(std::int32_t a_source, std::int32_t a_final, const MenuOverride& a_override)
	{
		using namespace NativePost;
		ZoneScopedN("CS.PostNative.MenuHdr");
		auto& r = R();
		auto f = r.frame;
		if (!IS().on || !f.read)
			return false;
		MenuData(a_override, f);
		const auto held = Menu().group.Held(0);
		if (!Menu().group.Registered())
			return true;
		if (!held || !held->key.levels) {
			Frame::Driver::NoteStepLag(Frame::SegmentId::Ui, Menu().group.Id(0), "a menu's HDR effect");
			return true;
		}
		EnterScope();
		if (RenderGraph::Engine::TonemapCallSite(static_cast<std::uint32_t>(a_source), static_cast<std::uint32_t>(a_final)))
			for (const auto& step : MenuHdrSteps(f, r.menuState, a_source, a_final, held->key.levels))
				StageMenu(step);
		LeaveScope();
		KeepTargets(a_final);
		return true;
	}

	void MenuSceneCopy(std::int32_t a_source, std::int32_t a_final)
	{
		using namespace NativePost;
		if (!IS().on)
			return;
		ZoneScopedN("CS.PostNative.MenuCopy");
		EnterScope();
		if (!StageMenuCopy(a_source, a_final, nullptr))
			Scaleform::NoteEffectHeldBack();
		LeaveScope();
		KeepTargets(a_final);
	}

	/** @brief LocalMapRenderer::Render's RenderEffect(0x62), AE 16335. Row 0 is 1 / size, rows 1 to 3 the form. */
	bool LocalMapEffect(const LocalMapForm& a_form)
	{
		using namespace NativePost;
		if (!IS().on)
			return false;
		ZoneScopedN("CS.PostNative.LocalMap");
		using T = RE::RENDER_TARGET;
		auto step = Step(WorldScope::MenuCopy, Effects::ISLocalMap, { .in = T::kLOCAL_MAP_SWAP, .out = T::kLOCAL_MAP }, 0);
		// CS's shader has three more rows than the engine's: the map's form, then Local Map Enhanced's look in two.
		step.rows = ExplicitRows(4);
		SetId(step.rows, 0, a_form.texel[0], a_form.texel[1]);
		SetId(step.rows, 1, a_form.look.colour ? 1.0f : 0.0f, a_form.look.round ? 1.0f : 0.0f, a_form.fogOfWar ? 0.0f : 1.0f, a_form.look.minOpacity);
		SetId(step.rows, 2, a_form.look.enhanced ? 1.0f : 0.0f, a_form.look.brightness, a_form.look.saturation, a_form.look.warmth);
		SetId(step.rows, 3, a_form.look.paper, a_form.look.outline);
		// One effect scope, whose end runs the step at the ImageSpace anchor.
		EnterScope();
		if (IS().scopeDepth == 0)
			return false;
		StageMenu(step);
		LeaveScope();
		return true;
	}

	/** @brief The end-of-frame effects (AE 105674). A slot CS has no steps for is an error, and the image goes past it. */
	void WorldEndOfFrame(std::int32_t a_source, std::int32_t a_final)
	{
		using namespace NativePost;
		ZoneScopedN("CS.PostNative.EndOfFrame");
		auto& r = R();
		auto& f = r.frame;
		// Upscaling's call-site hook has set the TAA state.
		f.taa = Util::GetTemporal();
		if (!HasFrame("the end-of-frame effects"))
			return;
		for (std::uint32_t slot = 0; slot < Slot::kCount; ++slot)
			if (const char* why = (f.slots >> slot & 1u) ? SlotGap(f, slot) : nullptr) {
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Ui, fmt::format("end-of-frame slot {} is not drawn: {}", slot, why));
				f.slots &= static_cast<std::uint8_t>(~(1u << slot));
			}
		const auto route = RouteOf(f, a_source, a_final, SpareTarget());
		EnterScope();
		for (const auto slot : route.pre)
			RunSlot(slot, false);
		LeaveScope();
		if (f.hdr) {
			ZoneScopedN("CS.PostNative.TonemapCallSite");
			if (RenderGraph::Engine::TonemapCallSite(static_cast<std::uint32_t>(route.hdrSource), static_cast<std::uint32_t>(route.hdrOut)))
				RunHdr(route.hdrOut);
		} else {
			EnterScope();
			Stage(Step(WorldScope::HdrCopy, Effects::ISCopy, {}, ChainGroup::kHdrCopy));
			LeaveScope();
		}
		EnterScope();
		auto tail = EofTailSteps(f, route);
		SaveShot().Expect();
		for (auto& step : tail) {
			if (step.key.scope == WorldScope::Screenshot)
				SaveShot().Offer();
			if (step.reset)
				step.submitted = [order = step.reset] {
					order->Served();
					static std::uint32_t s_logged = 0;
					if (s_logged < 64) {
						++s_logged;
						logger::info("[ORG] TAA: frame {} starts the history again", Frame::Driver::Current().frame);
					}
				};
			const bool queued = Stage(step);
			if (step.key.scope != WorldScope::Taa)
				continue;
			// The game asks for TAA some frames before a build with its pass runs. Those frames write no history.
			if (!queued)
				r.taaHistory.Stale();
		}
		for (const auto slot : route.ldr)
			RunSlot(slot, true);
		// The underwater mask is drawn over the last one, and rain and snow leave out what it marks. The game clears it only after its own depth
		// of field (AE 107385), which most frames at the waterline don't draw.
		if (Start().maskDrawn) {
			constexpr float kZero[4]{};
			Skeleton::ClearColour(RE::RENDER_TARGET::kUNDERWATER_MASK, kZero, [] { Start().maskDrawn = false; });
		}
		LeaveScope();
		if (f.screenshot)
			globals::game::renderer->UpdateViewPort(0, 0, false);
		KeepTargets(a_final);
	}
}
