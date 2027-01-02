// The lens flares: the engine's gather (SE 100274 / AE 106988) computed by CS and staged as the lens flare steps. The lights come from the shadow
// light set. A flare's history (its frames in a row and its texel in kLENSFLAREVIS) is kept here by render frame, where the engine keeps it in the
// light by game frame. Addresses without a version are AE 1.6.1170's.

#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "EnginePorts/ImageSpace/LensFlareData.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "RE/B/BSLensFlareRenderData.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace NativePost
	{
		namespace LensFlareRun
		{
			namespace
			{
				constexpr std::uint32_t kSlots = 16;         // kLENSFLAREVIS's texels, one a flare
				constexpr std::uint32_t kNewFlares = 15;     // the gather stops taking flares that need a texel at this many
				constexpr std::uint32_t kMostFlares = 16;    // and stops after this many flares seen
				constexpr float kEpsilon = 1.0e-6f;          // NiPoint3::Unitize's
				constexpr float kScreenTolerance = 1.0e-5f;  // WorldPtToScreenPt3's
				constexpr float kAngularFadeBase = 255.0f;
				// The history weights (AE 391126, SE 513347), a weight per kLENSFLAREVIS channel. The row is rotation + 4 * (frames seen - 1, at most
				// 3).
				constexpr std::array<std::array<float, 4>, 16> kHistoryWeights{ {
					{ 1.0f, 0.0f, 0.0f, 0.0f },
					{ 0.0f, 1.0f, 0.0f, 0.0f },
					{ 0.0f, 0.0f, 1.0f, 0.0f },
					{ 0.0f, 0.0f, 0.0f, 1.0f },
					{ 0.5f, 0.0f, 0.0f, 0.5f },
					{ 0.5f, 0.5f, 0.0f, 0.0f },
					{ 0.0f, 0.5f, 0.5f, 0.0f },
					{ 0.0f, 0.0f, 0.5f, 0.5f },
					{ 0.34f, 0.0f, 0.33f, 0.33f },
					{ 0.33f, 0.34f, 0.0f, 0.33f },
					{ 0.33f, 0.33f, 0.34f, 0.0f },
					{ 0.0f, 0.33f, 0.33f, 0.34f },
					{ 0.25f, 0.25f, 0.25f, 0.25f },
					{ 0.25f, 0.25f, 0.25f, 0.25f },
					{ 0.25f, 0.25f, 0.25f, 0.25f },
					{ 0.25f, 0.25f, 0.25f, 0.25f },
				} };

				using Float4 = std::array<float, 4>;

				using Light = DCLF::Features::Shadows::Native::ShadowLight;

				struct History
				{
					const RE::BSShadowLight* light = nullptr;  // a key, null for the sun
					std::uint64_t last = 0;
					std::uint32_t seen = 0;
					std::uint32_t slot = 0;
				};

				/** @brief Render thread. */
				struct State
				{
					std::vector<History> lights;  // the lights seen last frame
					History sun;
					std::array<Float4, kSlots> slots{};  // the visibility pass's texel positions
					std::uint32_t rotation = 0;          // the channel this frame's visibility pass writes
				};

				State& S()
				{
					static State state;
					return state;
				}

				/** @brief NiPoint3::Unitize (AE 18829). */
				RE::NiPoint3 Unitize(const RE::NiPoint3& a_v)
				{
					const float length = std::sqrt(a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z);
					if (kEpsilon < length) {
						const float inverse = 1.0f / length;
						return { a_v.x * inverse, a_v.y * inverse, a_v.z * inverse };
					}
					return {};
				}

				/** @brief NiCamera::WorldPtToScreenPt3. */
				bool WorldToScreen(const Snapshot::CameraView& a_camera, const RE::NiPoint3& a_p, float& a_x, float& a_y, float& a_z)
				{
					RE::NiPoint3 screen;
					if (!Snapshot::FrameCamera::WorldToScreen(a_camera, a_p, screen, kScreenTolerance))
						return false;
					a_x = screen.x;
					a_y = screen.y;
					a_z = screen.z;
					return true;
				}

				/** @brief The first column of the camera's world rotation. */
				RE::NiPoint3 ViewDirection(const Snapshot::CameraView& a_camera)
				{
					const auto& r = a_camera.rotation.entry;
					return { r[0][0], r[1][0], r[2][0] };
				}

				/**
				* @brief One frame's flares as the gather (AE 106989) finds them. A flare that was seen the frame before keeps its texel, others wait
				* for a free one. Returns how many were seen.
				*/
				std::uint32_t Gather(State& a_s, const LensFlareInputs& a_in, const Snapshot::CameraView& a_camera, std::uint64_t a_frame, std::span<const Light> a_lights)
				{
					std::uint32_t seen = 0;
					std::array<bool, kSlots> used{};
					// The flares that wait for a texel. history is 0 for the sun, i + 1 for lights[i].
					struct Waiting
					{
						Float4 position{};
						std::size_t history = 0;
					};
					std::array<Waiting, kNewFlares + 1> waiting{};
					std::uint32_t waitingCount = 0;
					std::vector<History> lights;
					lights.reserve(a_lights.size());
					const auto historyOf = [&](std::size_t a_index) -> History& { return a_index == 0 ? a_s.sun : lights[a_index - 1]; };
					const auto& eye = a_camera.position;
					const auto view = Unitize(ViewDirection(a_camera));
					if (a_in.sun) {
						const RE::NiPoint3 point{ a_in.sunDirection[0] + eye.x, a_in.sunDirection[1] + eye.y, a_in.sunDirection[2] + eye.z };
						Float4 position{ 0.0f, 0.0f, 0.0f, 1.0f };
						if (0.0f < a_in.sunVisibility && WorldToScreen(a_camera, point, position[0], position[1], position[2])) {
							const auto toSun = Unitize({ a_in.sunDirection[0], a_in.sunDirection[1], a_in.sunDirection[2] });
							if (0.0f < toSun.y * view.y + toSun.x * view.x + toSun.z * view.z) {
								position[1] = 1.0f - position[1];
								position[2] = 1.0f;
								if (a_frame != a_s.sun.last + 1) {
									a_s.sun.seen = 1;
									waiting[waitingCount++] = { position, 0 };
								} else {
									++a_s.sun.seen;
									used[a_s.sun.slot] = true;
									a_s.slots[a_s.sun.slot] = position;
								}
								a_s.sun.last = a_frame;
								++seen;
							}
						}
					}
					for (const auto& light : a_lights) {
						if (!light.lensFlare)
							continue;
						if (waitingCount >= kNewFlares)
							break;
						if (!light.hasNiLight)
							continue;
						const RE::NiPoint3 point{ light.position[0], light.position[1], light.position[2] };
						Float4 position{ 0.0f, 0.0f, 0.0f, 1.0f };
						if (!WorldToScreen(a_camera, point, position[0], position[1], position[2]))
							continue;
						const RE::NiPoint3 offset{ point.x - eye.x, point.y - eye.y, point.z - eye.z };
						const float distance = std::sqrt(offset.x * offset.x + offset.y * offset.y + offset.z * offset.z);
						const float past = (std::max)(distance - light.radius * light.lensFlare->fadeDistRadiusScale, 0.0f);
						const float fade = (std::min)(past / a_in.fadeDistance, 1.0f);
						const auto toLight = Unitize(offset);
						if (!(0.0f < view.x * toLight.x + view.y * toLight.y + view.z * toLight.z) || !(fade < 1.0f))
							continue;
						position[1] = 1.0f - position[1];
						const auto previous = std::ranges::find_if(a_s.lights, [&](const History& a_h) { return a_h.light == light.light; });
						lights.push_back(previous != a_s.lights.end() ? *previous : History{ .light = light.light });
						auto& now = lights.back();
						if (a_frame == now.last + 1) {
							++now.seen;
							used[now.slot] = true;
							a_s.slots[now.slot] = position;
						} else {
							now.seen = 1;
							waiting[waitingCount++] = { position, lights.size() };
						}
						now.last = a_frame;
						if (++seen > kMostFlares)
							break;
					}
					// The last texel is never handed out. A flare without one starts again next frame.
					std::uint32_t cursor = 0;
					for (std::uint32_t i = 0; i < waitingCount; ++i) {
						while (cursor < kSlots && used[cursor])
							++cursor;
						auto& history = historyOf(waiting[i].history);
						if (cursor >= kSlots - 1) {
							history.seen = 1;
							history.last = a_frame - 10;
						} else {
							history.slot = cursor;
							a_s.slots[cursor] = waiting[i].position;
						}
						++cursor;
					}
					a_s.lights = std::move(lights);
					return seen;
				}

				/** @brief A flare's place this frame (AE 106993). */
				struct Placement
				{
					Float4 position{};       // the sprites' vertex row: screen x, y and z (1 for the sun)
					float angle = 0.0f;      // the sprites' rotation, from the screen's centre
					float dot = 0.0f;        // the view direction against the direction to the flare
					float intensity = 0.0f;  // the sun's visibility, or the light's distance fade
					Float4 colour{};         // the light's diffuse, toward white by the flare's colour influence
				};

				bool Place(const LensFlareInputs& a_in, const WorldSettings& a_world, const Snapshot::CameraView& a_camera, const Light* a_light,
					const LensFlareData& a_data, float a_width, float a_height, Placement& a_out)
				{
					const auto& eye = a_camera.position;
					RE::NiPoint3 point;
					std::array<float, 3> diffuse{};
					if (a_light) {
						if (!a_light->hasNiLight)
							return false;
						point = { a_light->position[0], a_light->position[1], a_light->position[2] };
						a_out.intensity = 1.0f;
						diffuse = a_light->diffuse;
					} else {
						point = { a_in.sunDirection[0] + eye.x, a_in.sunDirection[1] + eye.y, a_in.sunDirection[2] + eye.z };
						a_out.intensity = a_in.sunVisibility;
						diffuse = a_world.sunColour;
					}
					const float influence = a_data.colorInfluence;
					a_out.colour = { (diffuse[0] - 1.0f) * influence + 1.0f, (diffuse[1] - 1.0f) * influence + 1.0f, (diffuse[2] - 1.0f) * influence + 1.0f, 0.0f };
					float x = 0.0f, y = 0.0f, z = 0.0f;
					if (!WorldToScreen(a_camera, point, x, y, z))
						return false;
					if (!a_light)
						z = 1.0f;
					const auto view = Unitize(ViewDirection(a_camera));
					RE::NiPoint3 toFlare{ a_in.sunDirection[0], a_in.sunDirection[1], a_in.sunDirection[2] };
					if (a_light) {
						toFlare = { point.x - eye.x, point.y - eye.y, point.z - eye.z };
						const float distance = std::sqrt(toFlare.x * toFlare.x + toFlare.y * toFlare.y + toFlare.z * toFlare.z);
						const float past = (std::max)(distance - a_light->radius * a_data.fadeDistRadiusScale, 0.0f);
						a_out.intensity = 1.0f - (std::min)(past / a_in.fadeDistance, 1.0f);
					}
					const auto direction = Unitize(toFlare);
					a_out.dot = direction.y * view.y + direction.x * view.x + direction.z * view.z;
					if (!(0.0f < a_out.dot) || !(0.0f < a_out.intensity))
						return false;
					a_out.position = { x, y, z, 0.0f };
					a_out.angle = std::atan2(((y - 0.5f) * a_height) / a_width, x - 0.5f);
					return true;
				}

				/** @brief A sprite's constants (AE 106994). */
				struct SpriteConstants
				{
					std::array<float, 2 * 4> vertex{};
					std::array<float, 4 * 4> pixel{};
				};

				SpriteConstants SpriteRows(const LensFlareInputs& a_in, const Placement& a_place, const LensFlareSpriteValues& a_sprite, bool a_sun, std::uint32_t a_seen,
					std::uint32_t a_slot, std::uint32_t a_rotation, float a_width, float a_height)
				{
					SpriteConstants c;
					std::copy_n(a_place.position.data(), 4, c.vertex.data() + 4);
					c.vertex[7] = 1.0f - (a_sprite.position + a_sprite.position);
					const float angle = (a_sprite.flags & 1) ? a_place.angle : 0.0f;
					const float sine = std::sin(angle), cosine = std::cos(angle);
					const float aspect = 1.0f / (a_width / a_height);
					c.vertex[0] = a_sprite.width * cosine * aspect;
					c.vertex[1] = a_sprite.width * sine;
					c.vertex[2] = -(a_sprite.height * sine * aspect);
					c.vertex[3] = a_sprite.height * cosine;
					const float exponent = std::pow(kAngularFadeBase, a_sprite.angularFade);
					const float fade = std::pow(a_place.dot, exponent - 1.0f);
					const std::array<float, 3> tint = a_sun ? a_in.sunTint : std::array<float, 3>{ 1.0f, 1.0f, 1.0f };
					for (std::uint32_t i = 0; i < 3; ++i)
						c.pixel[i] = a_sprite.opacity * a_sprite.tint[i] * fade * a_place.intensity * tint[i] * a_place.colour[i];
					c.pixel[3] = (a_sprite.flags & 2) ? 1.0f : 0.0f;
					const std::uint32_t history = a_seen < 4 ? (a_seen > 0 ? a_seen - 1 : 0) : 3;
					std::copy_n(kHistoryWeights[a_rotation + history * 4].data(), 4, c.pixel.data() + 4);
					c.pixel[8] = static_cast<float>(a_slot);
					c.pixel[12] = a_in.intensity;
					return c;
				}
			}
		}
	}

	LensFlareData ReadLensFlare(const RE::BSLensFlareRenderData& a_form)
	{
		LensFlareData flare{ .form = &a_form, .fadeDistRadiusScale = a_form.fadeDistRadiusScale, .colorInfluence = a_form.colorInfluence };
		for (const auto& sprite : a_form.sprites) {
			const auto* bytes = reinterpret_cast<const std::byte*>(sprite.get());
			const auto* texture = bytes ? *reinterpret_cast<const std::byte* const*>(bytes + 0x40) : nullptr;
			if (!texture)
				continue;
			auto& out = flare.sprites.emplace_back();
			std::memcpy(&out.values, bytes + 0x10, sizeof(out.values));
			// The renderer's texture, whose view is at +0x10.
			if (const auto* renderer = *reinterpret_cast<const std::byte* const*>(texture + 0x48))
				out.view.copy_from(Tripwire::Unwrap(*reinterpret_cast<ID3D11ShaderResourceView* const*>(renderer + 0x10)));
		}
		return flare;
	}

	namespace NativePost
	{
		LensFlareInputs ReadLensFlares()
		{
			LensFlareInputs in;
			in.on = *At<const bool>(REL::RelocationID(513349, 391128));                                                          // ToggleLensFlare's flag
			if (const auto* sun = *At<const RE::BSLensFlareRenderData* const>(REL::RelocationID(527915, 414867)); sun && in.on)  // the weather's sun lens flare
				in.sun = ReadLensFlare(*sun);
			const auto* direction = At<const float>(REL::RelocationID(527924, 414871));  // Sun::Update's direction to the sun
			in.sunDirection = { direction[0], direction[1], direction[2] };
			in.sunVisibility = *At<const float>(REL::RelocationID(527933, 414878));  // Sun::Update
			const auto* tint = At<const float>(REL::RelocationID(527934, 414879));   // the sky's sun flare colour
			in.sunTint = { tint[0], tint[1], tint[2] };
			in.fadeDistance = *At<const float>(REL::RelocationID(513351, 391131));
			in.intensity = *At<const float>(REL::RelocationID(513353, 391134));  // SetLensFlareGlobalIntensity
			return in;
		}

		void RunLensFlares()
		{
			using namespace LensFlareRun;
			auto& s = S();
			const auto* set = DCLF::Features::Shadows::Native::RenderSet();
			const std::span<const Light> lights = set ? std::span<const Light>(set->lights) : std::span<const Light>{};
			const auto& snapshot = Snapshot::Current();
			const auto* block = snapshot ? snapshot->Block<Block>() : nullptr;
			// The drawn camera, not the snapshot's: the flares sit on the image the world was drawn with.
			const auto* camera = snapshot ? &Snapshot::FrameCamera::View() : nullptr;
			// RunComposites notes the missing steps.
			if (Usable() && Chain().group.Registered() && block && block->lensFlares.on && camera && camera->valid) {
				const auto& in = block->lensFlares;
				if (Gather(s, in, *camera, Snapshot::Render().frame, lights) != 0) {
					const auto [width, height] = OutputExtent({ WorldScope::LensFlare, Effects::ISLensFlare });
					const auto* visibility = ShaderOf(NativePost::EffectIndex(Effects::ISLensFlareVisibility));
					const auto* sprites = ShaderOf(NativePost::EffectIndex(Effects::ISLensFlare));
					// The sprites' quad.
					const auto* quad = *REL::Relocation<const RE::BSGeometry**>{ REL::RelocationID(527927, 414874) }.get();
					if (!visibility || !sprites || !quad)
						RenderGraph::Fatal("lens flares", "the ImageSpace manager has no lens flare effects or sprite quad");
					StepInput visible;
					std::vector<StepInput> drawn;
					if (const char* why = NativeSteps::BuildRowsFrom(*visibility, s.slots[0].data(), kSlots, visible.rows))
						RenderGraph::Fatal("lens flares", std::format("the visibility pass's rows: {}", why));
					const auto flare = [&](const Light* a_light) {
						const auto& data = a_light ? a_light->lensFlare : in.sun;
						Placement place;
						if (!data || !Place(in, block->world, *camera, a_light, *data, width, height, place))
							return;
						// The gather may stop before a light.
						static const History kNone{ .seen = 1 };
						const History* history = &s.sun;
						if (a_light) {
							const auto found = std::ranges::find_if(s.lights, [&](const History& a_h) { return a_h.light == a_light->light; });
							history = found != s.lights.end() ? &*found : &kNone;
						}
						for (const auto& sprite : data->sprites) {
							const bool sun = in.sun && data->form == in.sun->form;
							const auto c = SpriteRows(in, place, sprite.values, sun, history->seen, history->slot, s.rotation, width, height);
							auto& input = drawn.emplace_back();
							if (const char* why = NativeSteps::BuildRowsFrom(*sprites, c.pixel.data(), static_cast<std::uint32_t>(c.pixel.size() / 4), input.rows))
								RenderGraph::Fatal("lens flares", std::format("a sprite's pixel rows: {}", why));
							if (const char* why = NativeSteps::BuildSpriteFrom(*sprites, { width, height }, c.vertex.data(), static_cast<std::uint32_t>(c.vertex.size() / 4), quad, sprite.view.get(),
									input.sprite))
								RenderGraph::Fatal("lens flares", std::format("a sprite: {}", why));
						}
					};
					flare(nullptr);
					for (const auto& light : lights)
						if (light.lensFlare)
							flare(&light);
					StageLensFlares(s.rotation, visible, drawn);
					s.rotation = (s.rotation + 1) & 3;
				}
			}
		}
	}
}
