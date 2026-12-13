// The native post chain, families 0 to 4.
//
// Family 0 is the snapshot (ImageSpaceFrame), read once at Renderer::Begin (read point A) and at RenderWorldPostProcess's entry
// (read point B), and CS's post state (the parities and the adapted luminance). Families 1 to 4 are the HDR effect, the end-of-frame
// effects, the pre-tonemap composites and RenderWorldPostProcess's body. Their containers are not called: CS stages the steps from the
// snapshot and writes back what engine code after the chain reads. A family stays on the engine's container only under another mod's
// hook.
//
// The globals are SE/AE pairs. SE's were matched statically and are untested at runtime.

#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "EngineZones.h"
#include "Features/PostProcessing.h"
#include "Features/VolumetricLighting/ORGVolumetricLighting.h"
#include "Globals.h"
#include "RenderGraph/Engine/CodeCheck.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/Hooks.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpaceBlock.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/StepSource.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Engine/Native/RenderScene.h"
#include "RenderGraph/Engine/Native/RenderThread.h"
#include "RenderGraph/Engine/Native/WorldPass.h"
#include "RenderGraph/Engine/Skeleton/SkeletonSites.h"
#include "RenderGraph/Engine/TonemapAnchor.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Variables.h"
#include "ShaderTools/LegacyGraphicsCompatibility.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	std::atomic<std::uint32_t> NativePost::g_saveShotsDone{ 0 };

	namespace NativePost
	{
		namespace
		{
			// Code constants of the engine's formulas (AE .rdata, read in Ghidra).
			constexpr float kFilmicBias = 0.004f;    // 0x141ad2814
			constexpr float kFilmicA = 6.2f;         // 0x141abb4c0
			constexpr float kFilmicB = 0.5f;         // 0x141ad285c
			constexpr float kFilmicC = 1.7f;         // 0x14179b0e4
			constexpr float kFilmicD = 0.06f;        // 0x141abb4b8
			constexpr float kFilmicPower = -2.2f;    // 0x141abb4c4
			constexpr float kAdaptRate = 0.01f;      // 0x141ad2818
			constexpr float kAdaptFrames = 30.0f;    // 0x141ad28e0
			constexpr float kAdaptMaxStep = 1.0f / 6.0f;  // the engine's longest update (BSTimer's clamp after a load)
			constexpr float kBlurCentre = 7.0f;      // 0x1417a6970
			constexpr float kDofNoRange = -1.0e8f;   // 0x141abf108
			// The depth of field's compute blur shaders' thread groups (ISBlurCS.hlsl's GRIDSIZE_X and GRIDSIZE_Y for 112 and 113).
			constexpr std::uint32_t kDofGridX = 480, kDofGridY = 270;
			constexpr float kGetHitTurn = 0.0017453278f;  // 0x141ac58d0: the timer to the double vision's angle (SE: / 3600 * 2 pi)
			constexpr float kGetHitRadius = 2.0f;          // 0x141ad288c: get hit's blurs take radius 2's weights
			constexpr float kWorldMapTexel = 0.5f;         // 0x141ad285c: the world map's texel row scale

			static_assert(sizeof(GameInputs::data) == kDataEnd - kDataFirst);

			/** @brief The full-screen blur's reset camera values (AE 0x142029cd8): Main::RenderWorld stores them when there is no world camera. */
			constexpr float kBlurCameraReset = 1.0f;

			/**
			* @brief Main::RenderWorld's camera test for the full-screen blur (inlined in AE 107142, SE 100424 calls it), once per render from the
			* snapshot's main camera: the camera moved when its position or its rotation's diagonal changed by more than kAdaptRate relative to
			* the last render. The engine runs it only while a_gate holds, and its blur reads the result. Native only.
			*/
			void StepBlurCamera(const Snapshot::CameraView* a_camera, bool a_gate);


			/** @brief The effect in the manager's slot a_slot, or 0. */
			std::uintptr_t EffectAt(std::uint32_t a_slot)
			{
				auto* manager = RE::ImageSpaceManager::GetSingleton();
				return manager && a_slot < manager->effects.free_idx() ? reinterpret_cast<std::uintptr_t>(manager->effects[static_cast<std::uint16_t>(a_slot)]) : 0;
			}

			/** @brief The render frame's drawn camera, in native mode. A world frame without one is fatal. */
			const Snapshot::CameraView& MainCamera()
			{
				const auto& drawn = Snapshot::FrameCamera::View();
				if (!drawn.valid)
					RenderGraph::Fatal("ImageSpace", "native post chain: the render frame has no main camera");
				return drawn;
			}

			void StepBlurCamera(const Snapshot::CameraView* a_camera, bool a_gate)
			{
				auto& r = R();
				if (!a_gate)
					return;
				if (!a_camera || !a_camera->valid) {
					r.blurRotation = { kBlurCameraReset, kBlurCameraReset, kBlurCameraReset };
					r.blurMoved = false;
					return;
				}
				const std::array<float, 3> position{ a_camera->position.x, a_camera->position.y, a_camera->position.z };
				const std::array<float, 3> rotation{ a_camera->rotation.entry[0][0], a_camera->rotation.entry[1][1], a_camera->rotation.entry[2][2] };
				bool moved = false;
				for (std::size_t i = 0; i < 3; ++i)
					moved = moved || (position[i] - r.blurPosition[i]) / r.blurPosition[i] > kAdaptRate || (rotation[i] - r.blurRotation[i]) / r.blurRotation[i] > kAdaptRate;
				r.blurMoved = moved;
				r.blurPosition = position;
				r.blurRotation = rotation;
			}

			/** @brief Where a param effect's constant ids land in PS b2 (the shader's table), as NativeSteps::BuildRows places them. */
			struct RowTable
			{
				bool made = false;
				std::uint32_t count = 0;
				std::array<std::uint8_t, 64> offsets{};
			};

			/** @brief Taken from the effect's shader on first use. A shader with explicit rows (+0x1A0) has none. */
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
					RenderGraph::Fatal("ImageSpace", fmt::format("native post chain: {} has no constant table CS can read", kEffects[a_effect].effectName));
				table.count = count;
				for (std::uint32_t id = 0; id < count; ++id)
					table.offsets[id] = static_cast<std::uint8_t>(pixel->constantTable[id]);
				return table;
			}

			/**
			* @brief The sample taps the HDR effects' constructors write once and the shaders read: ISHDRDownSample4's four (ids a_first on,
			* +-1 texel, weight 1/4) and ISHDRDownSample16's sixteen (a 4x4 grid at +-0.5 and +-1.5 texels, weight 1/16).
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

			/** @brief The bloom blur's tap table for radius a_radius (7 is the most): 15 float4 rows, x the offset in texels, z the weight. */
			std::array<std::array<float, 4>, 15> BlurTaps(std::int32_t a_radius, float a_fraction, bool a_vertical, float a_texel)
			{
				// ImageSpaceEffectBlur::UpdateParams (AE 108558): each tap's weight interpolates between the tables of radius - 1 and radius.
				const auto high = (std::min)(a_radius, 7);
				const auto low = (std::max)(a_radius - 1, 1);
				const auto weight = [&](std::int32_t a_r, std::uint32_t a_tap) {
					return *reinterpret_cast<const float*>(G().blurWeights + a_r * 0xF0 + a_tap * 16);
				};
				std::array<std::array<float, 4>, 15> taps{};
				for (std::uint32_t tap = 0; tap < 15; ++tap) {
					const float low_ = weight(low, tap);
					const float w = (weight(high, tap) - low_) * a_fraction + low_;
					const float offset = (static_cast<float>(tap) - kBlurCentre) * a_texel;
					taps[tap] = a_vertical ? std::array<float, 4>{ 0.0f, offset, w, 0.0f } : std::array<float, 4>{ offset, 0.0f, w, 0.0f };
				}
				return taps;
			}

			/** @brief The HDR effect's tonemap rows and the adaptation's rate row (ImageSpaceEffectHDR::UpdateParams, AE 107185). */
			void HdrParams(const ImageSpaceFrame& a_f, NativeSteps::Rows& a_tonemap, bool a_fade, NativeSteps::Rows* a_adapt)
			{
				if (a_fade)
					SetId(a_tonemap, 4, a_f.D(0x11c), a_f.D(0x120), a_f.D(0x124), a_f.D(0x118));
				float white = 0.0f;
				if (!a_f.filmic) {
					const float scale = a_f.reinhardWhite * a_f.D(0xdc);
					white = 1.0f / (scale * scale);
				} else {
					const float x = (std::max)(a_f.filmicWhite * a_f.D(0xdc) - kFilmicBias, 0.0f);
					white = std::pow(((x * kFilmicA + kFilmicB) * x) / ((x * kFilmicA + kFilmicC) * x + kFilmicD), kFilmicPower);
				}
				SetId(a_tonemap, 0, 0.0f);
				SetId(a_tonemap, 1, a_f.D(0xd8), white, a_f.filmic ? 1.0f : 0.0f, 0.0f);
				SetId(a_tonemap, 2, a_f.saturationBoost + a_f.D(0xec), 0.0f, a_f.D(0xf4) + a_f.brightnessBoost, a_f.D(0xf0) + a_f.contrastBoost);
				SetId(a_tonemap, 3, a_f.D(0xfc), a_f.D(0x100), a_f.D(0x104), a_f.D(0xf8));
				if (!a_adapt)
					return;
				// The engine adapts once a frame by that frame's time (shader timer 1), or by fConstHDRAdaptTimerForMenu while a menu pauses
				// the game. Native's render thread renders a snapshot more than once: each render adapts by its own wall time, so the eye
				// adapts in the same seconds however often the snapshot renders.
				const float frameTime = Native::RenderThread::Running() ? (std::min)(Snapshot::Render().delta, kAdaptMaxStep) : a_f.frameTime;
				const float dt = (a_f.menu ? a_f.menuTimer : frameTime) * kAdaptFrames;
				const float speed = a_f.adaptSpeed * a_f.D(0xc8);
				const float strong = std::pow((std::max)(1.0f - (kAdaptRate / (a_f.adaptStrength * a_f.D(0xe8))) * speed, 0.0f), dt);
				const float plain = std::pow((std::max)(1.0f - speed * kAdaptRate, 0.0f), dt);
				SetId(*a_adapt, 0, 0.0f);
				SetId(*a_adapt, 2, 0.0f, 0.0f, 1.0f - plain, 1.0f - strong);
			}

			/**
			* @brief The HDR effect's steps from a_source (ImageSpaceEffectHDR::Render, AE 107183): the adaptation reset, the downsample, the
			* luminance levels, the last level or its light adaptation, the bloom of the frame's radius and the tonemap. Advances a_state.
			*/
			std::vector<NativeStep> HdrSteps(const HdrPlace& a_place, const ImageSpaceFrame& a_f, PostState& a_state, std::int32_t a_source, std::uint32_t a_levels)
			{
				ZoneScopedN("CS.PostNative.HdrSteps");
				using E = Effects;
				using T = RE::RENDER_TARGET;
				std::vector<NativeStep> steps;
				const auto hdrStep = [&](E::ImageSpaceEffectEnum a_effect, std::uint32_t a_parity, std::uint32_t a_level = 0, std::optional<bool> a_last = std::nullopt) {
					const auto step = *HdrStepOf(a_place, a_effect, a_parity, a_level, a_levels, a_last);
					return Step(step.key.scope, step.key.effect, step.key.variant, step.group);
				};
				const bool fade = a_f.D(0x118) > 0.0f;
				const auto tonemapEffect = fade ? E::ISHDRTonemapBlendCinematicFade : E::ISHDRTonemapBlendCinematic;
				auto tonemap = hdrStep(tonemapEffect, 0);
				auto adaptRows = RowsOf(EffectIndex(E::ISHDRDownSample16LightAdapt));
				HdrParams(a_f, tonemap.rows, fade, &adaptRows);
				// UpdateParams clears the adaptation while it is off, and Render on the reset edge.
				if (a_f.adaptOff || a_state.resetPending) {
					a_state.adaptTarget = -1;
					a_state.resetPending = false;
				}
				{
					auto down = hdrStep(E::ISHDRDownSample4, 0);
					const auto [w, h] = a_f.Size(a_source);
					SetId(down.rows, 0, 1.0f);
					SetId(down.rows, 1, 1.0f / w, 1.0f / h);
					SetTaps(down.rows, 2, false);
					steps.push_back(std::move(down));
				}
				const std::int32_t least = a_f.stopAt2 && !a_f.adaptOff ? 2 : 1;
				std::int32_t width = static_cast<std::int32_t>(a_f.sizes[T::kHDR_DOWNSAMPLE0].first);
				std::int32_t height = static_cast<std::int32_t>(a_f.sizes[T::kHDR_DOWNSAMPLE0].second);
				std::int32_t target = T::kHDR_DOWNSAMPLE1, input = T::kHDR_DOWNSAMPLE0, adaptLevel = -1;
				std::uint32_t level = 0;
				const auto quarter = [](std::int32_t a_size) { return (a_size + 3) / 4; };
				while (least < width || least < height) {
					width = (std::max)(quarter(width), least);
					const auto next = quarter(height);
					height = (std::max)(next, least);
					const bool isLast = next <= least && width == least;
					if (isLast) {
						a_state.lumParity = 1 - a_state.lumParity;
						target += a_state.lumParity * 2;
					}
					const auto output = target++;
					if (a_state.adaptTarget < 0 || !isLast) {
						const auto effect = level == 0 ? E::ISHDRDownSample4RGB2Lum : E::ISHDRDownSample16Lum;
						const auto parity = static_cast<std::uint32_t>(a_state.lumParity);
						auto lum = hdrStep(effect, parity, level, isLast);
						const auto [w, h] = a_f.Size(input);
						SetId(lum.rows, 0, 0.0f);
						SetId(lum.rows, 1, 1.0f / w, 1.0f / h);
						SetTaps(lum.rows, 2, level != 0);
						steps.push_back(std::move(lum));
						if (!isLast)
							input = output;
					}
					adaptLevel = output;
					++level;
				}
				if (a_state.adaptTarget >= 0 && level > 0) {
					auto adapt = hdrStep(E::ISHDRDownSample16LightAdapt, static_cast<std::uint32_t>(a_state.lumParity), level - 1, true);
					adapt.rows = adaptRows;
					const auto [w, h] = a_f.Size(input);
					SetId(adapt.rows, 3, 1.0f / w, 1.0f / h);
					SetId(adapt.rows, 0, 0.0f);
					SetTaps(adapt.rows, 4, true);
					steps.push_back(std::move(adapt));
				}
				a_state.adaptTarget = adaptLevel;
				// The bloom: the blur effect of the radius index, its bright pass then its blur (ImageSpaceEffectBlur::UpdateParams). Post
				// Processing's bloom replaces it (its hook on the blur effect's Render skips the draws).
				if (!(globals::features::postProcessing.loaded && PostProcessing::SkipsVanillaBloom())) {
					const auto r = static_cast<std::uint32_t>(std::clamp(static_cast<std::int32_t>(a_f.D(0xcc)) - 1, 0, 6));
					const float threshold = a_f.bloomBoost + a_f.D(0xd0);
					const auto radius = a_f.blurRadius[r];
					const float fraction = [&] {
						const float value = 1.0f - (static_cast<float>(radius) - static_cast<float>(r + 1));
						return value == 0.0f ? 1.0f : value;
					}();
					const auto [w, h] = a_f.Size(T::kHDR_BLURSWAP);
					const auto vertical = BlurTaps(radius, fraction, true, 1.0f / h);
					const auto horizontal = BlurTaps(radius, fraction, false, 1.0f / w);
					const auto n = static_cast<std::uint32_t>((std::min)(radius, 7));
					// The HDR effect clears the blur effect's dynamic-viewport flag (+0x88) for its draw, so x is 1.
					const auto fill = [&](NativeSteps::Rows& a_rows, std::uint32_t a_first, const std::array<std::array<float, 4>, 15>& a_taps) {
						SetId(a_rows, a_first - 1, 1.0f, 0.0f, a_f.range, 1.0f / a_f.range);
						for (std::uint32_t tap = 0; tap < 2 * n + 1; ++tap) {
							const auto& t = a_taps[7 - n + tap];
							SetId(a_rows, a_first + tap, t[0], t[1], t[2], t[3]);
						}
					};
					auto bright = hdrStep(kBrightPasses[r], static_cast<std::uint32_t>(a_state.lumParity));
					if (a_f.blurBright[r]) {
						SetId(bright.rows, 0, threshold, a_f.D(0xd4));
						fill(bright.rows, 2, vertical);
					} else {
						fill(bright.rows, 1, vertical);
					}
					steps.push_back(std::move(bright));
					auto blur = hdrStep(kBloomBlurs[r], 0);
					fill(blur.rows, 1, horizontal);
					steps.push_back(std::move(blur));
				}
				tonemap.key = HdrStepOf(a_place, tonemapEffect, static_cast<std::uint32_t>(a_state.lumParity))->key;
				steps.push_back(std::move(tonemap));
				return steps;
			}

			/** @brief ISTemporalAA's six rows (AE 107276) for the output target a_output. */
			NativeSteps::Rows TaaRows(const ImageSpaceFrame& a_f, std::int32_t a_output)
			{
				auto rows = ExplicitRows(6);
				const auto [w, h] = a_f.Size(a_output);
				const float jx = a_f.jitter[0], jy = a_f.jitter[1];
				const float sx = std::ceil(jx) <= 0.5f ? 1.0f : -1.0f;
				const float sy = std::ceil(jy) <= 0.5f ? 1.0f : -1.0f;
				const auto tent = [](float a_v) { return a_v < -0.5f || a_v > 0.5f ? 0.0f : 1.0f - (std::abs(a_v) + std::abs(a_v)); };
				const float x0 = jx * 0.5f * w, y0 = jy * 0.5f * h;
				const float k = a_f.taaK;
				const float ta = tent(x0 * k * 0.5f), tb = tent(k * y0 * 0.5f), tc = tent(k * (y0 + sy) * 0.5f), td = tent((x0 + sx) * k * 0.5f);
				const float sum = tb * ta + tc * ta + tb * td + tc * td;
				const float rx = a_f.locked ? 1.0f : a_f.ratioX, ry = a_f.locked ? 1.0f : a_f.ratioY;
				const auto trunc = [](float a_v) { return static_cast<float>(static_cast<std::uint32_t>(static_cast<std::int64_t>(a_v))); };
				SetId(rows, 0, 1.0f / w, 1.0f / h, trunc(w * rx) * (1.0f / w), trunc(h * ry) * (1.0f / h));
				SetId(rows, 1, jx * 0.5f, jy * 0.5f);
				SetId(rows, 2, tb * ta / sum, tc * ta / sum, tb * td / sum, tc * td / sum);
				SetId(rows, 3, sx * (1.0f / w), sy * (1.0f / h));
				SetId(rows, 4, a_f.taaBlend[0], a_f.taaBlend[1], a_f.taaBlend[2], a_f.taaBlend[3]);
				SetId(rows, 5, a_f.cameraNear, a_f.cameraFar, a_f.menu ? 1.0f : 0.0f, a_f.taaThreshold);
				return rows;
			}

			/** @brief One end-of-frame slot effect's draw: the slot, its source and its destination. */
			struct SlotCall
			{
				std::uint32_t slot = 0;
				std::int32_t source = 0, destination = 0;
			};

			/**
			* @brief The end-of-frame routing, as RenderEndOfFrameEffects (AE 105674) picks its targets: the pre-tonemap slots, the HDR effect's
			* source and output, TAA's output, the post-tonemap (usesLDR) slots and the upsample's input.
			*/
			struct EofRoute
			{
				std::vector<SlotCall> pre, ldr;
				bool direct = false;
				std::int32_t hdrSource = 0, hdrOut = 0, taaOut = 0, image = 0;
				std::int32_t lastSlot = -1, slotCount = 0;
			};

			EofRoute RouteOf(const ImageSpaceFrame& a_f, std::int32_t a_source, std::int32_t a_final, std::int32_t a_spare)
			{
				EofRoute route;
				const auto active = [&](std::uint32_t a_slot) { return (a_f.slots >> a_slot & 1u) != 0; };
				for (std::uint32_t slot = 0; slot < 8; ++slot)
					if (active(slot)) {
						++route.slotCount;
						route.lastSlot = static_cast<std::int32_t>(slot);
					}
				std::int32_t source = a_source, spare = a_spare, lastLdr = -1;
				for (std::int32_t slot = 0; slot <= route.lastSlot; ++slot) {
					if (!active(static_cast<std::uint32_t>(slot)))
						continue;
					if (a_f.usesLdr && slot >= 3 && slot <= 7) {
						lastLdr = slot;
						continue;
					}
					route.pre.push_back({ static_cast<std::uint32_t>(slot), source, spare });
					std::swap(source, spare);
				}
				const bool dynamic = a_f.DynamicResolution();
				route.direct = !a_f.taa && lastLdr < 0 && !dynamic;
				route.hdrSource = source;
				route.hdrOut = route.direct ? a_final : RE::RENDER_TARGET::kIMAGESPACE_TEMP_COPY;
				if (route.direct)
					return route;
				std::int32_t image = route.hdrOut, other = RE::RENDER_TARGET::kIMAGESPACE_TEMP_COPY2;
				if (a_f.taa) {
					const bool toFinal = lastLdr < 0 && !dynamic;
					other = toFinal ? a_final : RE::RENDER_TARGET::kIMAGESPACE_TEMP_COPY2;
					route.taaOut = other;
					if (!toFinal) {
						image = other;
						other = route.hdrOut;
					}
				}
				if (lastLdr >= 0)
					for (std::int32_t slot = 3; slot < 8; ++slot) {
						if (!active(static_cast<std::uint32_t>(slot)))
							continue;
						const bool toFinal = slot == lastLdr && !dynamic;
						route.ldr.push_back({ static_cast<std::uint32_t>(slot), image, toFinal ? a_final : other });
						if (!toFinal)
							std::swap(image, other);
					}
				route.image = image;
				return route;
			}

			/** @brief The end-of-frame steps after the HDR effect (or its copy): TAA, the screenshot copy and the upsample. Advances a_state. */
			std::vector<NativeStep> EofTailSteps(const ImageSpaceFrame& a_f, PostState& a_state, const EofRoute& route)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				if (!route.direct && a_f.taa) {
					if (a_f.taaMode != 2)
						a_state.taaParity = 1 - a_state.taaParity;
					const auto history = static_cast<std::uint16_t>(Frame::Driver::Current().parity & 1u);
					const auto normals = EngineNormalsParity();
					const auto effect = a_f.taaWater ? E::ISTemporalAA_Water : E::ISTemporalAA;
					NativeStep taa{ .key = { WorldScope::Taa, effect, Variant::Taa(history, normals) }, .group = ChainGroup::kTaa,
						.effect = EffectIndex(effect) };
					taa.rows = TaaRows(a_f, route.taaOut);
					steps.push_back(std::move(taa));
				}
				if (!route.direct && a_f.screenshot)
					steps.push_back(Step(WorldScope::Screenshot, E::ISCopy, 0, ChainGroup::kScreenshot));
				if (!route.direct && a_f.upsample && a_f.DynamicResolution()) {
					auto up = Step(WorldScope::Upsample, E::ISUpsampleDynamicResolution, 0, ChainGroup::kUpsample);
					// The effect's constant table can be empty (its parameters are set explicitly, not by id). The shader reads one row at c0.
					if (up.rows.count == 0)
						up.rows = ExplicitRows(1);
					const auto [w, h] = a_f.Size(route.image);
					const auto scaled = [](float a_size, float a_ratio) { return static_cast<float>(static_cast<std::int32_t>(static_cast<std::int64_t>(a_size * a_ratio)) - 1); };
					SetId(up.rows, 0, a_f.ratioX, a_f.ratioY, scaled(w, a_f.ratioX) / w, scaled(h, a_f.ratioY) / h);
					steps.push_back(std::move(up));
				}
				return steps;
			}

			/**
			* @brief Before AE 1.7.99 the shaders' selector float is set at the draw by Legacy Graphics Compatibility's Render hooks, from the
			* parent effect's +0x88 (LegacyGraphicsCompatibilityShaders.cpp). The native steps set it in their rows the same way. A step with the
			* selector on scales its UVs by the dynamic-resolution ratios, so it draws in the dynamic-resolution part, as on D3D11; otherwise in
			* the whole output. Either way the image stays in the top-left part for the upsample.
			*/
			void SetLegacySelector(NativeStep& a_step, bool a_dynamic)
			{
				a_step.dynamicViewport = false;
				if (!LegacyGraphicsCompatibility::IsLegacyVersion())
					return;
				const auto translation = LegacyGraphicsCompatibility::GetLegacyImageSpaceSelectorTranslation(a_step.key.effect);
				if (!translation)
					return;
				// As the hook: it compares the float index with the param's size in rows, so the radial blur's (index 7, two rows) is never set.
				if (translation->floatIndex >= a_step.rows.count)
					return;
				const auto id = static_cast<std::uint32_t>(translation->floatIndex / 4);
				const float value = LegacyGraphicsCompatibility::ResolveLegacyImageSpaceSelector(*translation, a_dynamic);
				std::memcpy(a_step.rows.bytes.data() + (a_step.rows.offsets[id] + translation->floatIndex % 4) * 4u, &value, 4);
				a_step.dynamicViewport = value > 0.5f;
			}

			/** @brief One slot step: the slot's group and scope, variant 0, the effect's param rows all zero. */
			NativeStep SlotStep(std::uint32_t a_slot, bool a_ldr, Effects::ImageSpaceEffectEnum a_effect)
			{
				return Step(a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot, a_effect, 0, SlotGroup(a_slot, a_ldr));
			}

			/** @brief Refraction (ImageSpaceEffectRefraction::UpdateParams, AE 107745): one row, the manager's refraction tint. */
			std::vector<NativeStep> RefractionSteps(const ImageSpaceFrame& a_f)
			{
				std::vector<NativeStep> steps;
				auto step = SlotStep(1, false, Effects::ISRefraction);
				const auto& tint = a_f.refractionTint;
				SetId(step.rows, 0, tint[0], tint[1], tint[2], tint[3]);
				steps.push_back(std::move(step));
				return steps;
			}

			/**
			* @brief FXAA (slot 2, bFXAAEnabled:Display). The engine's effect fills its four rows once, at construction, from the display size.
			* Its pixel shader reads the first: one texel of the image.
			*/
			std::vector<NativeStep> FxaaSteps(const ImageSpaceFrame& a_f, const SlotCall& a_call)
			{
				std::vector<NativeStep> steps;
				auto step = SlotStep(2, false, Effects::ISFXAA);
				const auto [w, h] = a_f.Size(a_call.source);
				SetId(step.rows, 0, 1.0f / w, 1.0f / h);
				SetLegacySelector(step, false);
				steps.push_back(std::move(step));
				return steps;
			}

			/** @brief The radial blur (ImageSpaceEffectRadialBlur::UpdateParams, AE 107752): two rows of the ImageSpace data, copied. */
			std::vector<NativeStep> RadialSteps(const ImageSpaceFrame& a_f, bool a_ldr)
			{
				std::vector<NativeStep> steps;
				auto step = SlotStep(5, a_ldr, kEffects[static_cast<std::size_t>(a_f.radialEffect)].id);
				SetId(step.rows, 0, a_f.D(0x130), a_f.D(0x134), a_f.D(0x138), a_f.D(0x13c));
				SetId(step.rows, 1, a_f.D(0x144), a_f.D(0x148), a_f.D(0x140), 0.0f);
				SetLegacySelector(step, a_f.radialDynamic);
				steps.push_back(std::move(step));
				return steps;
			}

			/** @brief A compute blur pass of the depth of field. */
			NativeStep DofBlurStep(const ImageSpaceFrame& a_f, bool a_ldr, bool a_vertical, std::int32_t a_input, std::int32_t a_output)
			{
				using E = Effects;
				const auto effect = a_vertical ? E::ISDepthOfFieldBlurVCS : E::ISDepthOfFieldBlurHCS;
				NativeStep step{ .key = { a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot, effect, 0 }, .group = SlotGroup(3, a_ldr), .effect = EffectIndex(effect) };
				SetBlurCs(step, a_f.Size(a_input), a_f.Size(a_output), a_f.locked ? 1.0f : a_f.ratioX, a_f.locked ? 1.0f : a_f.ratioY, a_vertical, a_vertical ? kDofGridY : kDofGridX);
				return step;
			}

			/** @brief Whether the underwater data overrides the depth of field's param (mode 1). */
			bool DofOverride(const ImageSpaceFrame& a_f)
			{
				return a_f.underwater == 1 && a_f.underwaterData;
			}

			/**
			* @brief The depth of field (ImageSpaceEffectDepthOfField::Render and UpdateParams, AE 107385 and 107388; the underwater form
			* 0x1414e5610): the downsample, the compute blur and the composites its step flags turn on. SlotGap says which flags it draws.
			*/
			std::vector<NativeStep> DofSteps(const ImageSpaceFrame& a_f, const SlotCall& a_call, bool a_ldr)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				const auto& flags = a_f.dofSteps;
				const auto bitsOf = [](float a_mode) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(a_mode)); };
				// The ImageSpace data's DoF, or the underwater data's when the player is under water (mode 2).
				const bool fromUnderwater = a_f.underwater == 2 && a_f.underwaterData;
				float strength = fromUnderwater ? a_f.underwaterDof[0] : a_f.D(0x14c);
				float distance = fromUnderwater ? a_f.underwaterDof[1] : a_f.D(0x150);
				float range = fromUnderwater ? a_f.underwaterDof[2] : a_f.D(0x154);
				const auto bits = bitsOf(fromUnderwater ? a_f.underwaterDof[3] : a_f.D(0x158));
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
				// UpdateParams points list entry 2 at the form of the mode.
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
					// The downsample's rows (the end of UpdateParams, skipped in the underwater override): the source's texel size and the
					// four taps of its Setup (0x142033bb0).
					auto down = SlotStep(3, a_ldr, E::ISHDRDownSample4);
					const auto [w, h] = a_f.Size(a_call.source);
					SetId(down.rows, 0, 1.0f);
					SetId(down.rows, 1, 1.0f / w, 1.0f / h);
					SetTaps(down.rows, 2, false);
					steps.push_back(std::move(down));
				}
				if (flags[1]) {
					// BorrowTextures: the blur pair is rt26 and rt22 (rt25 and rt23 with usesLDR).
					const std::int32_t blur = 0x1a - (a_ldr ? 1 : 0), swap = 0x16 + (a_ldr ? 1 : 0);
					steps.push_back(DofBlurStep(a_f, a_ldr, false, blur, swap));
					steps.push_back(DofBlurStep(a_f, a_ldr, true, swap, blur));
				}
				for (std::uint32_t k = 2; k < 5; ++k) {
					if (!flags[k])
						continue;
					auto step = SlotStep(3, a_ldr, composites[k - 2]);
					const auto [w, h] = a_f.Size(a_call.destination);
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
			* @brief One draw of effects 9 to 15, the blurs the full-screen blur and get hit draw (ImageSpaceEffectBlur::UpdateParams, AE 108558):
			* radius index a_r, its weights interpolated by the radius its parent handed over (AE 415421), the texel size of the blur's swap
			* target a_swap. Its first draw takes the vertical taps, its second the horizontal ones. Row 0's x is 0 with the blur's flag (+0x88).
			*/
			NativeStep SlotBlurStep(const ImageSpaceFrame& a_f, std::uint32_t a_slot, bool a_ldr, std::uint32_t a_r, float a_handoff, std::int32_t a_swap, bool a_dynamic,
				bool a_vertical, std::uint32_t a_occurrence)
			{
				using E = Effects;
				constexpr std::array<E::ImageSpaceEffectEnum, 7> kHdr{ E::ISBlur3, E::ISBlur5, E::ISBlur7, E::ISBlur9, E::ISBlur11, E::ISBlur13, E::ISBlur15 };
				constexpr std::array<E::ImageSpaceEffectEnum, 7> kLdr{ E::ISNonHDRBlur3, E::ISNonHDRBlur5, E::ISNonHDRBlur7, E::ISNonHDRBlur9, E::ISNonHDRBlur11,
					E::ISNonHDRBlur13, E::ISNonHDRBlur15 };
				const auto effect = Chain().blurHdr[a_r] ? kHdr[a_r] : kLdr[a_r];
				auto step = Step(a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot, effect, Variant::Inner(static_cast<std::int32_t>(a_slot), effect, a_occurrence, false),
					SlotGroup(a_slot, a_ldr));
				const auto radius = a_f.slotBlurRadius[a_r];
				const float fraction = [&] {
					const float value = 1.0f - (static_cast<float>(radius) - a_handoff);
					return value == 0.0f ? 1.0f : value;
				}();
				const auto [w, h] = a_f.Size(a_swap);
				const auto taps = BlurTaps(radius, fraction, a_vertical, a_vertical ? 1.0f / h : 1.0f / w);
				const auto n = static_cast<std::uint32_t>(std::clamp(radius, 0, 7));
				SetId(step.rows, 0, a_dynamic ? 0.0f : 1.0f, 0.0f, a_f.range, 1.0f / a_f.range);
				for (std::uint32_t tap = 0; tap < 2 * n + 1; ++tap) {
					const auto& t = taps[7 - n + tap];
					SetId(step.rows, 1 + tap, t[0], t[1], t[2], t[3]);
				}
				return step;
			}

			/** @brief The full-screen blur's radius from manager +0x128: rounded up (down below zero), at least 2 while the camera moved. */
			std::int32_t FullBlurDrawnRadius(const ImageSpaceFrame& a_f)
			{
				const float amount = a_f.D(0x128);
				auto radius = static_cast<std::int32_t>(amount);
				if (radius != INT32_MIN && static_cast<float>(radius) != amount && !std::signbit(amount))
					++radius;
				if (a_f.fullBlurAtLeast2 && radius < 2)
					radius = 2;
				return radius;
			}

			/**
			* @brief The full-screen blur (ImageSpaceEffectFullScreenBlur::Render and UpdateParams, AE 108563 and 108564): the downsample into
			* rt22, the blur of its radius between rt22 and rt26, and the upsample back, which blends over the image below an amount of 1.
			* CS draws it in place, so the engine's copy of the input before the blend has no step. Legacy Graphics Compatibility's adapter gives
			* the blurs the effect's flag and sets the upsample's row 0 x to 1.
			*/
			std::vector<NativeStep> FullBlurSteps(const ImageSpaceFrame& a_f, const SlotCall& a_call, bool a_ldr)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				const auto scope = a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot;
				const auto group = SlotGroup(6, a_ldr);
				const float amount = a_f.D(0x128);
				{
					auto down = Step(scope, E::ISHDRDownSample4, Variant::Inner(6, E::ISHDRDownSample4, 0, false), group);
					const auto [w, h] = a_f.Size(a_call.source);
					SetId(down.rows, 0, 0.0f);
					SetId(down.rows, 1, 1.0f / w, 1.0f / h);
					SetTaps(down.rows, 2, false);
					steps.push_back(std::move(down));
				}
				if (const auto radius = FullBlurDrawnRadius(a_f); radius >= 1 && radius <= 7) {
					const auto r = static_cast<std::uint32_t>(radius - 1);
					const bool dynamic = a_f.fullBlurLegacy ? a_f.fullBlurDynamic : a_f.slotBlurDynamic[r];
					steps.push_back(SlotBlurStep(a_f, 6, a_ldr, r, amount, RE::RENDER_TARGET::kHDR_DOWNSAMPLE0, dynamic, true, 0));
					steps.push_back(SlotBlurStep(a_f, 6, a_ldr, r, amount, RE::RENDER_TARGET::kHDR_DOWNSAMPLE0, dynamic, false, 1));
				}
				{
					const bool blended = amount < 1.0f;
					auto up = Step(scope, E::ISHDRDownSample4, Variant::Inner(6, E::ISHDRDownSample4, 1, blended), group);
					const auto [w, h] = a_f.Size(a_call.destination);
					SetId(up.rows, 0, a_f.fullBlurLegacy ? 1.0f : 0.0f);
					SetId(up.rows, 1, 1.0f / w, 1.0f / h, (std::min)(amount, 1.0f), 0.0f);
					SetTaps(up.rows, 2, false);
					steps.push_back(std::move(up));
				}
				return steps;
			}

			/**
			* @brief Get hit (ImageSpaceEffectGetHit::UpdateParams, AE 108553, drawn by the base Render): the copy into the get-hit buffer, the
			* radius-index-1 blur twice (radius 2's weights), and the double vision over the image. Its rows turn with the timer.
			*/
			std::vector<NativeStep> GetHitSteps(const ImageSpaceFrame& a_f, bool a_ldr)
			{
				using E = Effects;
				std::vector<NativeStep> steps;
				const auto scope = a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot;
				const auto group = SlotGroup(7, a_ldr);
				steps.push_back(Step(scope, E::ISCopy, Variant::Inner(7, E::ISCopy, 0, false), group));
				for (std::uint32_t k = 0; k < 4; ++k)
					steps.push_back(SlotBlurStep(a_f, 7, a_ldr, 1, kGetHitRadius, RE::RENDER_TARGET::kGETHIT_BUFFER, a_f.getHitDynamic, k % 2 == 0, k));
				auto vision = Step(scope, E::ISDoubleVision, Variant::Inner(7, E::ISDoubleVision, 0, false), group);
				const float strength = a_f.D(0x12c);
				const float angle = a_f.timer * kGetHitTurn;
				SetId(vision.rows, 0, 0.0f, 0.0f, a_f.getHitScale * a_f.getHitAmount, a_f.getHitAmount);
				SetId(vision.rows, 1, std::sin(angle) * strength, std::cos(angle) * strength, 1.0f, 1.0f);
				SetLegacySelector(vision, a_f.getHitDynamic);
				steps.push_back(std::move(vision));
				return steps;
			}

			/**
			* @brief The world map (ImageSpaceEffectWorldMap::UpdateParams, AE 107802): the far blur from the camera's near and far, the blur row
			* MapMenu writes, and half a texel of the destination.
			*/
			std::vector<NativeStep> WorldMapSteps(const ImageSpaceFrame& a_f, const SlotCall& a_call)
			{
				std::vector<NativeStep> steps;
				auto step = SlotStep(0, false, kEffects[static_cast<std::size_t>(a_f.worldMapEffect)].id);
				SetId(step.rows, 0, kDofNoRange, a_f.cameraNear, a_f.cameraFar - a_f.cameraNear, a_f.cameraFar * a_f.cameraNear);
				const auto& dof = a_f.worldMapDof;
				SetId(step.rows, 1, dof[0], dof[1], dof[2], dof[3]);
				const auto [w, h] = a_f.Size(a_call.destination);
				SetId(step.rows, 2, kWorldMapTexel / w, kWorldMapTexel / h);
				SetLegacySelector(step, a_f.worldMapDynamic);
				// ISWorldMap.hlsl scales its UVs whatever the selector.
				step.dynamicViewport = true;
				steps.push_back(std::move(step));
				return steps;
			}

			/** @brief Whether another mod hooks a slot's effect: the engine's RenderEffect then draws it. */
			bool SlotIsForeign(std::uint32_t a_slot)
			{
				return (Settings().foreignSlots >> a_slot & 1u) != 0;
			}

			/** @brief Why CS has no steps for an active slot this frame, or null. */
			const char* SlotGap(const ImageSpaceFrame& a_f, std::uint32_t a_slot)
			{
				const auto& flags = a_f.dofSteps;
				switch (a_slot) {
				case 0:
					return a_f.worldMapEffect < 0 ? "the world map's shader is not one CS covers" : nullptr;
				case 3:
					if (flags[1] && !a_f.dofCompute)
						return "the depth of field's blur is set to its pixel shaders, and only the compute blur has steps";
					{
						// UpdateParams writes one composite's param, picked by the flags. Another one's holds an earlier frame's values.
						const std::uint32_t written = flags[3] ? 3u : flags[4] ? 4u :
						                                                         2u;
						for (std::uint32_t k = 2; k < 5; ++k)
							if (flags[k] && (k != written || (DofOverride(a_f) && k != 4)))
								return "the depth of field draws a composite whose parameters this frame did not set";
					}
					return nullptr;
				case 4:
					return "the slot has no effect";
				case 5:
					return a_f.radialEffect < 0 ? "the radial blur's shader is not one CS covers" : nullptr;
				default:
					return nullptr;
				}
			}

			/** @brief A slot's steps. SlotGap has said CS has them. */
			std::vector<NativeStep> SlotSteps(const ImageSpaceFrame& a_f, const SlotCall& a_call, bool a_ldr)
			{
				switch (a_call.slot) {
				case 0:
					return WorldMapSteps(a_f, a_call);
				case 1:
					return RefractionSteps(a_f);
				case 2:
					return FxaaSteps(a_f, a_call);
				case 3:
					return DofSteps(a_f, a_call, a_ldr);
				case 5:
					return RadialSteps(a_f, a_ldr);
				case 6:
					return FullBlurSteps(a_f, a_call, a_ldr);
				case 7:
					return GetHitSteps(a_f, a_ldr);
				default:
					return {};
				}
			}

			// Native mode.

			/** @brief Whether a step is one of the RenderWorld scopes' (WorldSteps.cpp), not the post chain's. */
			bool WorldStepKey(const StepKey& a_key)
			{
				switch (a_key.scope) {
				case WorldScope::Reflections:
				case WorldScope::Ssao:
				case WorldScope::Snow:
				case WorldScope::SsaoComposite:
				case WorldScope::WaterBlend:
					return true;
				default:
					return false;
				}
			}

			/** @brief Writes the state back where engine code reads it: the luminance parity, the adapted luminance, the reset flag. */
			void WriteBackHdr(const PostState& a_state)
			{
				auto& g = G();
				*g.lumParity = a_state.lumParity;
				// Native mode's capture takes the reset on the game thread.
				if (!NativeBlock())
					*g.adaptReset = false;
				auto& adapted = *g.adapted;
				// As the engine's ImageSpaceTexture assignment and reset (AE 0x1414e8d60, 0x1414e8b50): a target, no texture, no depth.
				if (adapted.texture)
					adapted.texture.reset();
				adapted.renderTarget = static_cast<RE::RENDER_TARGET>(a_state.adaptTarget);
				adapted.unk0C = static_cast<std::uint32_t>(-1);
			}

			/** @brief The levels of the build the frame holds for the HDR part, which the luminance keys count. 0 with none held. */
			std::uint32_t HeldLevels()
			{
				const auto held = Chain().group.Held(1);
				return held ? held->levels : 0u;
			}

			/**
			* @brief A menu scene's ImageSpace data in a_data: the manager's override (+0xB0) as ImageSpaceManager's copy (AE 0x141482ba0: clear
			* 0x1414cab10, copy 0x1414cab40, clear) and finish (AE 0x141482c90, 0x1414cabb0) make it, in their float operations. Data 0x6C to
			* 0x83 keep what a_data held (the HDR effect reads none of it). False without an override.
			*/
			bool MenuData(std::array<float, 37>& a_data)
			{
				const auto base = ManagerBase();
				const auto override = base ? Field<std::uintptr_t>(base, 0xb0) : 0;
				if (!override)
					return false;
				const auto* source = reinterpret_cast<const float*>(override);
				for (std::uint32_t i = 0; i < 20; ++i)
					a_data[i] = source[i];
				// The copy keeps +0x30 at +0x98 and scales +0x34 to +0x3C by it; the finish divides them back while +0x30 is positive.
				const float kept = a_data[12];
				a_data[13] = kept * a_data[13];
				a_data[14] = a_data[14] * kept;
				a_data[15] = kept * a_data[15];
				if (0.0f < a_data[12]) {
					const float inverse = 1.0f / a_data[12];
					a_data[12] = kept;
					a_data[13] = inverse * a_data[13];
					a_data[14] = inverse * a_data[14];
					a_data[15] = inverse * a_data[15];
				}
				// Cleared: +0x50 to +0x6B and +0x84; the finish then copies +0x40 to +0x4C into +0x84 to +0x90.
				for (std::uint32_t i = 20; i < 27; ++i)
					a_data[i] = 0.0f;
				for (std::uint32_t i = 0; i < 4; ++i)
					a_data[33 + i] = a_data[16 + i];
				return true;
			}

			/** @brief A menu scene's HDR steps from a_source into a_final: the world HDR effect's, from a_data with the adaptation reset (AE 0x1414d13c0). */
			std::vector<NativeStep> MenuHdrSteps(const ImageSpaceFrame& a_frame, PostState& a_state, std::int32_t a_source, std::int32_t a_final, std::uint32_t a_levels)
			{
				a_state.adaptTarget = -1;
				a_state.resetPending = false;
				// The menu render swaps the framebuffer range for 1 around its draws (AE 0x140972590: 414582 and 414583 from constants), which
				// the bloom blur's rows read (observed: 1, 1).
				auto frame = a_frame;
				frame.range = 1.0f;
				return HdrSteps({ .menu = true, .source = a_source, .final = a_final }, frame, a_state, a_source, a_levels);
			}

			/** @brief The manager's spare image-space target (+0x60), which the slots ping-pong with. */
			std::int32_t SpareTarget()
			{
				return Field<std::int32_t>(ManagerBase(), 0x60);
			}

			/**
			* @brief One end-of-frame slot: its steps staged natively, then what its Render writes that engine code reads (refraction's drawn
			* flags, the underwater mask's flag), or the engine's RenderEffect for a slot another mod hooks.
			*/
			void RunSlot(const SlotCall& a_call, bool a_ldr)
			{
				auto& r = R();
				const auto& g = G();
				if (SlotIsForeign(a_call.slot)) {
					ZoneScopedN("CS.PostNative.SlotEffect (engine RenderEffect)");
					static REL::Relocation<void (*)(void*, std::uint32_t, std::uint64_t, std::uint64_t, std::uint64_t)> renderEffect{ REL::RelocationID(99025, 105676) };
					renderEffect(RE::ImageSpaceManager::GetSingleton(), a_call.slot, static_cast<std::uint64_t>(a_call.source), static_cast<std::uint64_t>(a_call.destination), 0);
					++r.slotEngine;
					return;
				}
				ZoneScopedN("CS.PostNative.SlotEffect");
				const auto steps = SlotSteps(r.frame, a_call, a_ldr);
				bool composite = false;
				for (const auto& step : steps) {
					Stage(step);
					composite |= step.key.effect != Effects::ISHDRDownSample4 && !step.compute;
				}
				// The full-screen blur sets alpha blend mode 1 around its blended upsample and leaves mode 0.
				if (a_call.slot == 6 && r.frame.D(0x128) < 1.0f) {
					auto& shadow = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
					if (shadow.alphaBlendMode != 0) {
						shadow.alphaBlendMode = 0;
						shadow.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
					}
				}
				// Get hit's base Render gives its blur (effect 10) its own flag, which stays for the full-screen blur's next draw of it.
				if (a_call.slot == 7)
					if (auto* manager = RE::ImageSpaceManager::GetSingleton(); manager && 10 < manager->effects.free_idx() && manager->effects[10])
						Field<bool>(reinterpret_cast<std::uintptr_t>(manager->effects[10]), 0x88) = r.frame.getHitDynamic;
				// Refraction's Render (AE 107744) clears the flags refraction geometry sets, which its IsActive reads.
				if (a_call.slot == 1) {
					g.refractionDrawn[0] = false;
					g.refractionDrawn[1] = false;
				}
				// The depth of field's Render (AE 107385) clears the underwater mask to zero after a composite once the mask was drawn, and
				// its flag. The skeleton's clear pass at the post chain's place takes the clear; without one it is the D3D11 clear.
				if (a_call.slot == 3 && composite && *g.underwaterMaskWritten) {
					constexpr FLOAT kZero[4]{};
					auto* view = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kUNDERWATER_MASK].RTV;
					if (view && !RenderGraph::Engine::Skeleton::Sites::TakeColourClear(globals::d3d::context, view, kZero))
						globals::d3d::context->ClearRenderTargetView(view, kZero);
					*g.underwaterMaskWritten = false;
				}
				++r.slotNative;
			}
			using ::RenderGraph::Engine::CodeCheck::FollowJumps;
			using ::RenderGraph::Engine::CodeCheck::InModule;
			using ::RenderGraph::Engine::CodeCheck::OwnModule;
		}
	}

	namespace NativePost
	{
		Config& Settings()
		{
			static Config config;
			return config;
		}

		bool Native(std::uint8_t a_family)
		{
			return !(Settings().foreign & a_family);
		}

		Globals& G()
		{
			static Globals globals;
			return globals;
		}

		void ResolveGlobals()
		{
			auto& g = G();
			g.filmic = At<bool>(513490, 391339);
			g.reinhardWhite = At<float>(513492, 391342);
			g.filmicWhite = At<float>(513494, 391345);
			g.saturationBoost = At<float>(513472, 391312);
			g.contrastBoost = At<float>(513467, 391305);
			g.contrastBoostMap = At<float>(513480, 391324);
			g.brightnessBoost = At<float>(513470, 391309);
			g.brightnessBoostMap = At<float>(513478, 391321);
			g.adaptSpeed = At<float>(513484, 391330);
			g.adaptStrength = At<float>(513486, 391333);
			g.menuTimer = At<float>(513482, 391327);
			g.bloomBoost = At<float>(513474, 391315);
			g.bloomBoostMap = At<float>(513476, 391318);
			g.stopAt2 = At<bool>(513488, 391336);
			g.worldMap = At<bool>(528107, 415052);
			g.adaptOff = At<bool>(528106, 415051);
			g.adaptReset = At<bool>(528108, 415053);
			g.frameTime = At<float>(513214, 390954);
			g.range = At<float>(513233, 390973);
			g.taaReset = At<bool>(513663, 391591);
			g.taaK = At<float>(513664, 391592);
			g.taaBlend = At<float>(513665, 391593);
			g.taaThreshold = At<float>(513677, 391611);
			g.lumParity = At<std::int32_t>(528109, 415054);
			g.adapted = At<RE::ImageSpaceTexture>(513464, 391302);
			g.blurWeights = At<std::byte>(513468, 391307, -0xE8);
			g.eof = At<bool>(513299, 391055);
			g.hdr = At<bool>(513463, 391301);
			g.volumetric = At<bool>(527940, 414913);
			g.currentCamera = At<RE::NiCamera*>(527667, 414580);
			g.worldSceneGraph = At<std::uintptr_t>(528087, 415032);
			g.dofCamera = At<std::uintptr_t>(528062, 415007);
			g.frameCounter = At<std::uint32_t>(525008, 411489);
			g.targets = At<RE::BSGraphics::RenderTargetManager>(524970, 411451);
			g.vlSettings = reinterpret_cast<decltype(g.vlSettings)>(REL::RelocationID(100297, 107014).address());
			g.vlColour = reinterpret_cast<decltype(g.vlColour)>(REL::RelocationID(100300, 107017).address());
			g.applyVl = reinterpret_cast<decltype(g.applyVl)>(REL::RelocationID(100475, 107193).address());
			g.blurVl = reinterpret_cast<decltype(g.blurVl)>(REL::RelocationID(100486, 107206).address());
			g.lensFlares = reinterpret_cast<decltype(g.lensFlares)>(REL::RelocationID(100274, 106988).address());
			g.composites = reinterpret_cast<decltype(g.composites)>(REL::RelocationID(99024, 105675).address());
			g.setTarget = reinterpret_cast<decltype(g.setTarget)>(REL::RelocationID(75646, 77453).address());
			g.setDepth = reinterpret_cast<decltype(g.setDepth)>(REL::RelocationID(75647, 77454).address());
			g.eofCallSite = REL::RelocationID(100430, 107148).address() + REL::Relocate(0x1F0, 0x1E7);
			g.refractionDrawn = At<bool>(528345, 415291);
			g.underwater = At<std::int32_t>(513267, 391008);
			for (std::uint64_t i = 0; i < 7; ++i) {
				g.underwaterFog[i] = At<float>(528176 + i, 415121 + i);
				g.dofCustom[i] = At<float>(528191 + i, 415136 + i);
			}
			g.dofCompute = At<bool>(513727, 391684);
			g.underwaterMaskWritten = At<bool>(513680, 391616);
			g.blurCamera = At<float>(528495, 415441);
			g.blurCameraMoved = At<bool>(528476, 415422);
			g.blurCameraGate = At<bool>(527646, 414598);
			g.getHitScale = At<float>(528473, 415419);
			g.getHitAmount = At<float>(528474, 415420);
			g.timer = At<float>(513213, 390953);
			g.worldMapDof = At<float>(528355, 415301);
			g.ready = true;
		}

		Runtime& R()
		{
			static Runtime runtime;
			return runtime;
		}

		std::uintptr_t ManagerBase()
		{
			return reinterpret_cast<std::uintptr_t>(RE::ImageSpaceManager::GetSingleton());
		}

		PostState EngineState()
		{
			PostState out;
			const auto& g = G();
			out.lumParity = *g.lumParity;
			out.adaptTarget = g.adapted->renderTarget;
			out.resetPending = *g.adaptReset;
			if (const auto base = ManagerBase())
				if (const auto taa = Field<std::uintptr_t>(base, 0x1f0))
					out.taaParity = Field<std::int32_t>(taa, 0x34);
			return out;
		}

		void ReadGameA(GameInputs& a_in)
		{
			const auto& g = G();
			const auto base = reinterpret_cast<std::uintptr_t>(CS_ENGINE_READ(ImageSpace, CapturePoint, RE::ImageSpaceManager::GetSingleton()));
			if (!g.ready || !base)
				return;
			std::memcpy(a_in.data.data(), reinterpret_cast<const void*>(base + kDataFirst), sizeof(a_in.data));
			a_in.filmic = *g.filmic;
			a_in.worldMap = *g.worldMap;
			a_in.adaptOff = *g.adaptOff;
			a_in.stopAt2 = *g.stopAt2;
			auto* ui = CS_ENGINE_READ(UI, CapturePoint, RE::UI::GetSingleton());
			a_in.menu = ui && ui->numPausesGame != 0;
			a_in.reinhardWhite = *g.reinhardWhite;
			a_in.filmicWhite = *g.filmicWhite;
			a_in.saturationBoost = *g.saturationBoost;
			a_in.contrastBoost = a_in.worldMap ? *g.contrastBoostMap : *g.contrastBoost;
			a_in.brightnessBoost = a_in.worldMap ? *g.brightnessBoostMap : *g.brightnessBoost;
			a_in.adaptSpeed = *g.adaptSpeed;
			a_in.adaptStrength = *g.adaptStrength;
			a_in.bloomBoost = a_in.worldMap ? *g.bloomBoostMap : *g.bloomBoost;
			a_in.frameTime = *g.frameTime;
			a_in.menuTimer = *g.menuTimer;
			a_in.range = *g.range;
			for (std::uint32_t r7 = 0; r7 < 7; ++r7) {
				const auto blur = EffectAt(0x17u + r7);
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
			a_in.taaK = *g.taaK;
			std::memcpy(a_in.taaBlend.data(), g.taaBlend, sizeof(a_in.taaBlend));
			a_in.taaThreshold = *g.taaThreshold;
			a_in.read = true;
		}

		void ReadGameB(GameInputs& a_in)
		{
			const auto& g = G();
			const auto base = reinterpret_cast<std::uintptr_t>(CS_ENGINE_READ(ImageSpace, CapturePoint, RE::ImageSpaceManager::GetSingleton()));
			if (!g.ready || !base)
				return;
			// The slots' IsActive read only game state (the ImageSpace data, the effects' enabled flags, the underwater state), except
			// refraction's, which reads the flags its geometry sets while the frame draws (ReadB).
			a_in.gameSlots = 0;
			if (a_in.eof)
				for (std::uint32_t slot = 0; slot < 8; ++slot) {
					auto* effect = reinterpret_cast<RE::ImageSpaceEffect*>(EffectAt(slot));
					if (slot != 1 && effect && effect->IsActive())
						a_in.gameSlots |= static_cast<std::uint8_t>(1u << slot);
				}
			a_in.screenshot = Field<bool>(base, 0x211);
			a_in.frameCounter = *g.frameCounter;
			std::memcpy(a_in.refractionTint.data(), reinterpret_cast<const void*>(base + 0x98), sizeof(a_in.refractionTint));
			a_in.dofCompute = *g.dofCompute;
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
			a_in.dofDynamic = EffectAt(3) && Field<bool>(EffectAt(3), 0x88);
			a_in.radialDynamic = EffectAt(5) && Field<bool>(EffectAt(5), 0x88);
			// The radial blur draws the one shader its Setup picked by quality (AE 107750): its list's first entry.
			a_in.radialEffect = -1;
			if (const auto radial = EffectAt(5))
				if (const auto* list = Field<RE::ImageSpaceEffect* const*>(radial, 0x18); list && list[0])
					a_in.radialEffect = EffectOf(static_cast<const RE::BSImagespaceShader*>(list[0]));
			// The world map (slot 0) draws the one shader its Setup picked (AE 0x1414fdb70: with or without the sky blur).
			a_in.worldMapEffect = -1;
			if (const auto map = EffectAt(0)) {
				if (const auto* list = Field<RE::ImageSpaceEffect* const*>(map, 0x18); list && list[0])
					a_in.worldMapEffect = EffectOf(static_cast<const RE::BSImagespaceShader*>(list[0]));
				a_in.worldMapDynamic = Field<bool>(map, 0x88);
			}
			std::memcpy(a_in.worldMapDof.data(), g.worldMapDof, sizeof(a_in.worldMapDof));
			// The full-screen blur (slot 6) and get hit (slot 7). Their blurs are effects 9 to 15: radius (+0x90) and flag (+0x88).
			for (std::uint32_t r = 0; r < 7; ++r)
				if (const auto blur = EffectAt(9 + r)) {
					a_in.slotBlurRadius[r] = Field<std::int32_t>(blur, 0x90);
					a_in.slotBlurDynamic[r] = Field<bool>(blur, 0x88);
				}
			if (const auto full = EffectAt(6)) {
				a_in.fullBlurDynamic = Field<bool>(full, 0x88);
				// Legacy Graphics Compatibility's full-screen blur adapter adds an eleventh entry (its HasElevenSlots and the copy there).
				const auto& object = *reinterpret_cast<const RE::ImageSpaceEffect*>(full);
				a_in.fullBlurLegacy = object.effects.size() >= 11 && object.effectParams.size() >= 11 && object.effectTextures.size() >= 11 && object.effects[10];
			}
			a_in.getHitDynamic = EffectAt(7) && Field<bool>(EffectAt(7), 0x88);
			a_in.getHitScale = *g.getHitScale;
			a_in.getHitAmount = *g.getHitAmount;
			a_in.timer = *g.timer;
		}

		const Block* NativeBlock()
		{
			if (!RenderGraph::Engine::DrivesFrame())
				return nullptr;
			return Snapshot::CurrentBlock<Block>();
		}

		void ReadA()
		{
			ZoneScopedN("CS.PostNative.ReadA");
			auto& r = R();
			auto& f = r.frame;
			f = {};
			const auto& g = G();
			const auto base = ManagerBase();
			if (!g.ready || !base)
				return;
			CheckForeignHooksOnce();
			const auto* block = NativeBlock();
			if (block)
				static_cast<GameInputs&>(f) = block->inputs;
			else
				ReadGameA(f);
			if (!f.read)
				return;
			// The sizes of the targets the adopted revision binds. A native resize writes the render target manager's sizes at once, and
			// the frames before its revision is adopted still run the builds made for the old ones (a larger screen adds a luminance
			// level). A target the set does not declare keeps the manager's size.
			const auto shapes = Frame::Vars::Adopted(Frame::Vars::EngineTargetShapes());
			for (std::uint32_t t = 0; t < f.sizes.size(); ++t) {
				const auto& data = g.targets->renderTargetData[t];
				f.sizes[t] = { data.width, data.height };
				if (t < shapes.colours.size() && shapes.colours[t].width)
					f.sizes[t] = { shapes.colours[t].width, shapes.colours[t].height };
			}
			r.state = EngineState();
			// Native mode's resets come from the snapshot's count (RunHdr), not the engine's flag.
			if (block) {
				r.state.resetPending = false;
				f.screenshot = SaveScreenshotDue();
			}
			if (Frame::Driver::Current().frame % 300 == 0)
				logger::info("[ORG] native post chain: {} steps staged natively; native frames hdr {} eof {} composites {} post {}, "
							 "end-of-frame frames on the engine {} (last slots {:#x}); slot effects native {}, through RenderEffect {}; "
							 "native reflections {} SSAO calls {} water blends {}, on the engine {} {} {}; game inputs from the {}",
					r.staged, r.native[0], r.native[1], r.native[2], r.native[3], r.engine[1], r.lastSlots, r.slotNative, r.slotEngine, r.native[4],
					r.native[5], r.native[6], r.engine[4], r.engine[5], r.engine[6], block ? "snapshot" : "engine at its hooks");
			r.frameNumber = Frame::Driver::Current().frame;
		}

		void ReadB()
		{
			ZoneScopedN("CS.PostNative.ReadB");
			auto& f = R().frame;
			const auto& g = G();
			const auto base = ManagerBase();
			f.readB = false;
			if (!f.read || !base)
				return;
			const auto* block = NativeBlock();
			if (!block)
				ReadGameB(f);
			f.slots = f.gameSlots;
			if (auto* refraction = reinterpret_cast<RE::ImageSpaceEffect*>(EffectAt(1)); f.eof && refraction && refraction->IsActive())
				f.slots |= 1u << 1;
			R().lastSlots = f.slots;
			f.vlParity = Frame::PostChain::VolumetricParity();
			if (block) {
				// Native: CS's VL render, from the snapshot.
				f.volumetric = ORGVolumetricLighting::NativeActive();
				f.vlColour = ORGVolumetricLighting::NativeColour();
			} else {
				// VL's activity changes with the cell during the frame (VL Render), so it stays a read here.
				const auto vlEffect = Field<std::uintptr_t>(base, 0x170);
				f.volumetric = *g.volumetric && vlEffect && Field<bool>(vlEffect, 0x08);
				// The VL composite's colour: the sun shadow light's diffuse blended with the VL colour (107017). VL Render (107023) fills the
				// settings block during the frame.
				if (const auto settings = g.vlSettings())
					g.vlColour(settings, &f.vlColour[0], &f.vlColour[1], &f.vlColour[2]);
			}
			// The world camera: the snapshot's main camera in native mode.
			if (block) {
				const auto& frustum = MainCamera().frustum;
				f.cameraNear = frustum.fNear;
				f.cameraFar = frustum.fFar;
			} else if (const auto camera = *g.worldSceneGraph ? Field<std::uintptr_t>(*g.worldSceneGraph, 0x128) : 0) {
				f.cameraNear = Field<float>(camera, 0x160);
				f.cameraFar = Field<float>(camera, 0x164);
			}
			f.jitter = Snapshot::FrameCamera::Jitter();
			if (const auto dof = EffectAt(3))
				if (const auto* steps = Field<const bool*>(dof, 0x98))
					std::memcpy(f.dofSteps.data(), steps, sizeof(f.dofSteps));
			// Native's driver took the camera's near and far in its game half; the engine's own skeleton leaves the camera in place.
			if (const auto& prepared = Native::Scene::Current(); prepared.valid) {
				if (prepared.dofCamera) {
					f.dofNear = prepared.dofNear;
					f.dofFar = prepared.dofFar;
				}
			} else if (*g.dofCamera) {
				f.dofNear = Field<float>(*g.dofCamera, 0x160);
				f.dofFar = Field<float>(*g.dofCamera, 0x164);
			}
			// The full-screen blur's Render (AE 108563) blurs at radius 2 or more while Main::RenderWorld saw the camera move. Native keeps
			// that camera test itself (CS drives RenderWorld); guest reads what the engine's RenderWorld kept.
			if (block) {
				const auto& r = R();
				const bool gate = block->world.blurCameraGate;
				StepBlurCamera(&MainCamera(), gate);
				const bool reset = r.blurRotation == std::array<float, 3>{ kBlurCameraReset, kBlurCameraReset, kBlurCameraReset };
				f.fullBlurAtLeast2 = !reset && r.blurMoved && gate;
			} else {
				const bool reset = g.blurCamera[0] == 1.0f && g.blurCamera[1] == 1.0f && g.blurCamera[2] == 1.0f;
				f.fullBlurAtLeast2 = !reset && *g.blurCameraMoved && *g.blurCameraGate;
			}
			f.readB = true;
		}

		void ReadEndOfFrame()
		{
			auto& f = R().frame;
			// The dynamic-resolution ratios, their lock and the upsample's activity change with Upscaling's call-site hook too (native
			// mode's upscalers render through the engine's dynamic resolution).
			const auto resolution = Snapshot::FrameCamera::DynamicResolution();
			f.ratioX = resolution.ratios.width;
			f.ratioY = resolution.ratios.height;
			f.locked = resolution.locked;
			if (const auto base = ManagerBase())
				if (const auto upsample = Field<std::uintptr_t>(base, 0x1f8))
					f.upsample = Field<bool>(upsample, 0x08);
			if (const auto base = ManagerBase())
				if (const auto taa = Field<std::uintptr_t>(base, 0x1f0)) {
					f.taa = Field<bool>(taa, 0x18);
					f.taaMode = NativeBlock() ? RenderGraph::Engine::Native::WorldPass::TaaForm() : Field<std::int32_t>(taa, 0x2c);
					f.taaWater = Field<bool>(taa, 0x38);
				}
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
				RenderGraph::Fatal("ImageSpace", "native post chain: an effect it stages is not covered");
			return static_cast<std::size_t>(index);
		}

		NativeStep Step(WorldScope a_scope, Effects::ImageSpaceEffectEnum a_effect, std::uint16_t a_variant, std::uint8_t a_group)
		{
			NativeStep step{ .key = { a_scope, a_effect, a_variant }, .group = a_group, .effect = EffectIndex(a_effect) };
			step.rows = RowsOf(step.effect);
			return step;
		}

		void SetBlurCs(NativeStep& a_step, std::pair<float, float> a_input, std::pair<float, float> a_output, float a_rx, float a_ry, bool a_vertical, std::uint32_t a_grid)
		{
			const auto [w, h] = a_input;
			const auto [ow, oh] = a_output;
			a_step.compute = true;
			a_step.rows = ExplicitRows(2);
			const auto trunc = [](float a_v) { return static_cast<float>(static_cast<std::int32_t>(static_cast<std::int64_t>(a_v))); };
			SetId(a_step.rows, 0, 1.0f / ow, 1.0f / oh);
			SetId(a_step.rows, 1, (trunc(w * a_rx) - 1.0f) / w, (trunc(h * a_ry) - 1.0f) / h);
			// The dispatch covers the input's render-size area: one group per line along the blur, GRIDSIZE texels per group across it.
			const auto up = [](float a_v) { return static_cast<std::uint32_t>(std::ceil(a_v)); };
			const auto x = up(w * a_rx), y = up(h * a_ry);
			a_step.groups = a_vertical ? std::array<std::uint32_t, 3>{ x, (y + a_grid - 1) / a_grid, 1 } : std::array<std::uint32_t, 3>{ (x + a_grid - 1) / a_grid, y, 1 };
		}

		std::vector<NativeStep> CompositeSteps(const ImageSpaceFrame& a_f)
		{
			std::vector<NativeStep> steps;
			if (!a_f.volumetric)
				return steps;
			auto vl = Step(WorldScope::Composite, Effects::ISCompositeVolumetricLighting, static_cast<std::uint16_t>(a_f.vlParity), ChainGroup::kComposite);
			// An explicit setter (AE 108775 and its forms) copies one row.
			vl.rows = ExplicitRows(1);
			SetId(vl.rows, 0, a_f.vlColour[0], a_f.vlColour[1], a_f.vlColour[2], 1.0f);
			steps.push_back(std::move(vl));
			return steps;
		}

		bool Stage(const NativeStep& a_step)
		{
			ZoneScopedN("CS.PostNative.Stage");
			StepSource::SetRows(a_step.rows);
			bool taken = false;
			{
				const ArmedStep armed(a_step.effect, ShaderOf(a_step.effect), a_step.compute, !a_step.dynamicViewport);
				taken = WorldStepKey(a_step.key) ? StageWorldKey(a_step.key, a_step.effect, a_step.compute, a_step.groups) :
				                                   StageChainKey(a_step.key, a_step.group, a_step.effect, a_step.compute, a_step.groups);
			}
			++R().staged;
			return taken;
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

		void RunHdr(std::int32_t a_source, std::int32_t a_output)
		{
			ZoneScopedN("CS.PostNative.Hdr");
			auto& r = R();
			if (Usable() && Frame::PostChain::LuminanceLevels() != RaisedShape().luminanceLevels)
				RaiseShape("ImageSpace: the HDR effect's luminance chain changed");
			const auto levels = HeldLevels();
			if (levels == 0) {
				return;
			}
			// The adaptation reset follows the snapshot's count: the first HDR effect after the count moved resets, however often a
			// snapshot renders and whatever frames without the effect came between.
			if (const auto* block = NativeBlock(); block && block->adaptResets != r.adaptResets) {
				r.state.resetPending = true;
				r.adaptResets = block->adaptResets;
			}
			EnterScope(ScopeKind::HDR);
			{
				const ChainHdrGuard chain;
				for (const auto& step : HdrSteps({}, r.frame, r.state, a_source, levels))
					Stage(step);
				LeaveScope();
			}
			WriteBackHdr(r.state);
			KeepTargets(a_output);
			++r.native[0];
		}

		bool RunMenuHdr(std::int32_t a_source, std::int32_t a_final)
		{
			ZoneScopedN("CS.PostNative.MenuHdr");
			auto& r = R();
			auto f = r.frame;
			if (!f.read || !MenuData(f.data))
				return false;
			const auto held = Menu().group.Held(0);
			if (!Menu().group.Registered() || !held || !held->levels) {
				return true;
			}
			auto state = r.state;
			EnterScope(ScopeKind::HDR);
			RenderGraph::Engine::TonemapCallSite(static_cast<std::uint32_t>(a_source), static_cast<std::uint32_t>(a_final), [&](std::uint32_t a_from) {
				for (const auto& step : MenuHdrSteps(f, state, static_cast<std::int32_t>(a_from), a_final, held->levels)) {
					StepSource::SetRows(step.rows);
					{
						const ArmedStep armed(step.effect, ShaderOf(step.effect));
						StageMenuKey(step.key, true, step.effect, false, {}, -1);
					}
					++r.staged;
				}
			});
			LeaveScope();
			r.state = state;
			WriteBackHdr(state);
			KeepTargets(a_final);
			return true;
		}

		bool RunLocalMap(float a_texelX, float a_texelY)
		{
			ZoneScopedN("CS.PostNative.LocalMap");
			using T = RE::RENDER_TARGET;
			auto step = Step(WorldScope::MenuCopy, Effects::ISLocalMap, Variant::InOut(T::kLOCAL_MAP_SWAP, T::kLOCAL_MAP), 0);
			SetId(step.rows, 0, a_texelX, a_texelY);
			// As the engine's RenderEffect: one effect scope, whose end runs the staged step at the ImageSpace anchor.
			EnterScope(ScopeKind::Effect);
			if (IS().scopeDepth == 0)
				return false;
			StepSource::SetRows(step.rows);
			bool taken = false;
			{
				const ArmedStep armed(step.effect, ShaderOf(step.effect));
				taken = StageMenuKey(step.key, true, step.effect, false, {}, -1);
			}
			++R().staged;
			LeaveScope();
			return taken;
		}

		bool HasFrame(std::string_view a_what)
		{
			const auto& f = R().frame;
			const char* why = !f.read                     ? "the frame has no ImageSpace inputs from the game" :
			                  !f.readB                    ? "the frame's inputs at the post chain's start were not read" :
			                  !Chain().group.Registered() ? "the post chain's steps are not registered" :
			                                                nullptr;
			if (why)
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Post, fmt::format("{}: {}; nothing is drawn", a_what, why));
			return !why;
		}

		void RunEndOfFrame(std::int32_t a_source, std::int32_t a_final)
		{
			ZoneScopedN("CS.PostNative.EndOfFrame");
			auto& r = R();
			auto& f = r.frame;
			const auto& g = G();
			const auto base = ManagerBase();
			for (std::uint32_t slot = 0; slot < 8; ++slot)
				if (const char* why = (f.slots >> slot & 1u) && !SlotIsForeign(slot) ? SlotGap(f, slot) : nullptr) {
					Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Post, fmt::format("end-of-frame slot {} is not drawn: {}", slot, why));
					f.slots &= static_cast<std::uint8_t>(~(1u << slot));
				}
			const auto route = RouteOf(f, a_source, a_final, SpareTarget());
			// The active slot count and the last slot, as the engine counts them.
			Field<std::int32_t>(base, 0x3c) = route.slotCount;
			Field<std::int32_t>(base, 0x40) = route.lastSlot;
			EnterScope(ScopeKind::Effect);
			for (const auto& call : route.pre)
				RunSlot(call, false);
			LeaveScope();
			if (f.hdr) {
				ZoneScopedN("CS.PostNative.TonemapCallSite");
				RenderGraph::Engine::TonemapCallSite(static_cast<std::uint32_t>(route.hdrSource), static_cast<std::uint32_t>(route.hdrOut),
					[&](std::uint32_t a_from) { RunHdr(static_cast<std::int32_t>(a_from), route.hdrOut); });
			} else {
				EnterScope(ScopeKind::Effect);
				Stage(Step(WorldScope::HdrCopy, Effects::ISCopy, 0, ChainGroup::kHdrCopy));
				LeaveScope();
			}
			const auto taa = Field<std::uintptr_t>(base, 0x1f0);
			EnterScope(ScopeKind::Effect);
			const auto tail = EofTailSteps(f, r.state, route);
			for (const auto& step : tail)
				if (step.key.scope != WorldScope::Upsample)
					Stage(step);
			for (const auto& call : route.ldr)
				RunSlot(call, true);
			for (const auto& step : tail)
				if (step.key.scope == WorldScope::Upsample)
					Stage(step);
			LeaveScope();
			// TAA's helper (AE 107270): the reset is consumed, the parity and row 0 kept on the object, the form back to 0.
			if (taa && !route.direct && f.taa) {
				// Native mode's capture takes the reset on the game thread (TaaResetDue applies it).
				if (!NativeBlock())
					*g.taaReset = false;
				Field<std::int32_t>(taa, 0x30) = 0;
				Field<std::int32_t>(taa, 0x34) = r.state.taaParity;
				const auto [w, h] = f.Size(route.taaOut);
				const float rx = f.locked ? 1.0f : f.ratioX, ry = f.locked ? 1.0f : f.ratioY;
				const auto trunc = [](float a_v) { return static_cast<float>(static_cast<std::uint32_t>(static_cast<std::int64_t>(a_v))); };
				Field<float>(taa, 0x1c) = 1.0f / w;
				Field<float>(taa, 0x20) = 1.0f / h;
				Field<float>(taa, 0x24) = trunc(w * rx) * (1.0f / w);
				Field<float>(taa, 0x28) = trunc(h * ry) * (1.0f / h);
				if (NativeBlock())
					RenderGraph::Engine::Native::WorldPass::SetTaaForm(0);
				else
					Field<std::int32_t>(taa, 0x2c) = 0;
			}
			if (!route.direct && f.screenshot) {
				// Native mode reports the copy back; the capture completes the request on the game thread (Screenshots.cpp).
				if (const auto* block = NativeBlock()) {
					g_saveShotsDone.store(block->saveShots, std::memory_order_release);
				} else {
					Field<bool>(base, 0x211) = false;
					Field<std::uint64_t>(base, 0x218) = f.frameCounter;
				}
				globals::game::renderer->UpdateViewPort(0, 0, false);
			}
			KeepTargets(a_final);
			if (!route.direct && f.upsample && f.DynamicResolution())
				globals::game::renderer->UpdateViewPort(0, 0, true);
			++r.native[1];
		}

		void RunBody(std::uint32_t a_target)
		{
			ZoneScopedN("CS.PostNative.Body");
			auto& r = R();
			const auto& g = G();
			const auto base = ManagerBase();
			auto* tls = RE::GetStaticTLSData();
			const auto taskFlag = tls->taskFlag;
			tls->taskFlag = 0x21;
			auto* camera = reinterpret_cast<RE::NiCamera*>(Field<std::uintptr_t>(*g.worldSceneGraph, 0x128));
			*g.currentCamera = camera;
			std::array<std::byte, 16> port{};
			std::memcpy(port.data(), reinterpret_cast<const std::byte*>(camera) + 0x174, port.size());
			if (const auto dof = Field<std::uintptr_t>(Field<std::uintptr_t>(base, 0x28), 0x18); dof && r.frame.readB) {
				Field<float>(dof, 0x150) = r.frame.dofFar;
				Field<float>(dof, 0x14c) = r.frame.dofNear;
			}
			for (std::uint32_t slot = 0; slot < 4; ++slot)
				g.setTarget(g.targets, slot, -1, 3, true);
			g.setDepth(g.targets, -1, 3, false);
			if (r.frame.volumetric) {
				const auto b = r.frame.vlParity;
				g.applyVl(Field<std::uintptr_t>(base, 0x170), b + 0x2b, (b ^ 1) + 0x2b);
				g.blurVl(Field<std::uintptr_t>(base, 0x188), (b ^ 1) + 0x2b, b + 0x2b, 0x2d);
			}
			{
				ZoneScopedN("CS.PostNative.LensFlareGather (engine)");
				g.lensFlares(camera);
			}
			g.composites(RE::ImageSpaceManager::GetSingleton(), 1, 1);
			using EndOfFrame = void (*)(void*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
			const auto site = g.eofCallSite;
			// CS calls it, not the engine: past the engine-render detector's count.
			const auto endOfFrame = reinterpret_cast<EndOfFrame>(EngineZones::CallTarget(site));
			endOfFrame(RE::ImageSpaceManager::GetSingleton(), 1, a_target, 1, 0);
			std::memcpy(reinterpret_cast<std::byte*>(Field<std::uintptr_t>(*g.worldSceneGraph, 0x128)) + 0x174, port.data(), port.size());
			tls->taskFlag = taskFlag;
			++r.native[3];
		}

		void RunNativeBody(std::uint32_t a_target)
		{
			ZoneScopedN("CS.PostNative.Body");
			auto& r = R();
			const auto& g = G();
			if (r.frame.volumetric)
				ORGVolumetricLighting::Get().ApplyNative();
			{
				ZoneScopedN("CS.PostNative.LensFlares");
				RunLensFlares();
			}
			g.composites(RE::ImageSpaceManager::GetSingleton(), 1, 1);
			using EndOfFrame = void (*)(void*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
			const auto endOfFrame = reinterpret_cast<EndOfFrame>(EngineZones::CallTarget(g.eofCallSite));
			endOfFrame(RE::ImageSpaceManager::GetSingleton(), 1, a_target, 1, 0);
			++r.native[3];
		}

		std::string ForeignAt(std::string_view a_name, std::uintptr_t a_entry, std::uintptr_t a_original)
		{
			const auto game = GetModuleHandleW(nullptr);
			const auto own = OwnModule();
			const auto entry = FollowJumps(a_entry);
			if (!InModule(entry, own))
				return fmt::format("{} (entry {:#x}) leads to {:#x}, outside Community Shaders", a_name, a_entry, entry);
			if (a_original) {
				const auto original = FollowJumps(a_original);
				const auto* code = reinterpret_cast<const std::uint8_t*>(a_original);
				const bool jumps = code[0] == 0xE9 || code[0] == 0xEB || (code[0] == 0xFF && code[1] == 0x25);
				if (jumps && !InModule(original, game) && !InModule(original, own))
					return fmt::format("{}'s original code jumps to {:#x}, another module", a_name, original);
			}
			return {};
		}

		std::string ForeignSlot(std::string_view a_name, const void* a_object, std::uint32_t a_slot, std::uintptr_t a_expected)
		{
			if (!a_object)
				return {};
			const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(a_object);
			if (vtable[a_slot] == a_expected)
				return {};
			return fmt::format("{}'s vtable slot {} is {:#x}, not the engine's {:#x}", a_name, a_slot, vtable[a_slot], a_expected);
		}
	}
}
