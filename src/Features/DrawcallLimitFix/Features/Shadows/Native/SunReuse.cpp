#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunReuse.h"

#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Publication.h"
#include "Snapshot/ShadowCameras.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <utility>

namespace DCLF::Features::Shadows::Native
{
	namespace
	{
		constexpr float kMargin = 0.15f;  // the box's extra half side, as a fraction of the slice's bounding sphere
		// The same along the sun. Smaller, because the depth bias is a share of the map's depth range: a deeper box lights thin casters' backs.
		constexpr float kDepthMargin = 0.05f;
		constexpr float kFilterTexels = 4.0f;  // kept free inside the box's sides, for the masks' filter taps
		constexpr float kDepthPad = 20.0f;     // units past the slice's depth range, as the engine pads a cascade's

		struct Axes
		{
			RE::NiPoint3 view, up, right;
		};

		Axes AxesOf(const RE::NiMatrix3& a_rotation)
		{
			const auto& r = a_rotation.entry;
			return { { r[0][0], r[1][0], r[2][0] }, { r[0][1], r[1][1], r[2][1] }, { r[0][2], r[1][2], r[2][2] } };
		}

		/** @brief A range along each of the light's axes: right, up and view. */
		struct Range
		{
			std::array<float, 3> low{ FLT_MAX, FLT_MAX, FLT_MAX }, high{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		};

		/** @brief A cascade's map, as it was last drawn. */
		struct Map
		{
			bool valid = false;
			bool drawing = false;  // placed at the last frame, whose shadow epoch may not have been submitted
			std::uint32_t frames = 0;
			RE::NiMatrix3 rotation;
			Range box;
			float radius = 0.0f, texel = 0.0f;
			ShadowCameras::Camera camera;
			std::array<float, 16> transform{};
		};

		struct State
		{
			const RE::BSShadowLight* light = nullptr;
			std::uint32_t resolution = 0;
			std::uint64_t snapshot = 0;
			std::array<Map, 3> maps{};
		};

		State& Maps()
		{
			static State state;
			return state;
		}

		std::atomic<bool>& On()
		{
			static std::atomic<bool> on{ !::Switches::Off("CS_DCLF_SUN_REUSE") };
			return on;
		}

		/** @brief The view slice between a_near and a_far in the light's axes. */
		Range SliceRange(const Snapshot::CameraView& a_drawn, const Axes& a_light, float a_near, float a_far)
		{
			const auto view = AxesOf(a_drawn.rotation);
			const auto& f = a_drawn.frustum;
			Range range;
			for (const float distance : { a_near, a_far })
				for (const float x : { f.fLeft, f.fRight })
					for (const float y : { f.fBottom, f.fTop }) {
						const RE::NiPoint3 corner = a_drawn.position + (view.view + view.right * x + view.up * y) * distance;
						const std::array<float, 3> at{ corner.Dot(a_light.right), corner.Dot(a_light.up), corner.Dot(a_light.view) };
						for (std::size_t i = 0; i < 3; ++i) {
							range.low[i] = (std::min)(range.low[i], at[i]);
							range.high[i] = (std::max)(range.high[i], at[i]);
						}
					}
			return range;
		}

		/**
		 * @brief The slice's bounding sphere: its centre's distance along the view, and its radius. A turning camera keeps the radius, so
		 * the map's texels keep their size. The centre is where the near and far corners are equally far, at most the far plane.
		 */
		std::pair<float, float> SliceSphere(const RE::NiFrustum& a_frustum, float a_near, float a_far)
		{
			const float x = (std::max)(std::abs(a_frustum.fLeft), std::abs(a_frustum.fRight));
			const float y = (std::max)(std::abs(a_frustum.fTop), std::abs(a_frustum.fBottom));
			const float k = x * x + y * y;
			const float centre = (std::min)(0.5f * (a_near + a_far) * (1.0f + k), a_far);
			return { centre, std::sqrt((a_far - centre) * (a_far - centre) + a_far * a_far * k) };
		}

		bool Covers(const Map& a_map, const Range& a_slice)
		{
			const float side = kFilterTexels * a_map.texel;
			for (std::size_t i = 0; i < 3; ++i) {
				const float spare = i < 2 ? side : 0.0f;
				if (!(a_slice.low[i] >= a_map.box.low[i] + spare && a_slice.high[i] <= a_map.box.high[i] - spare))
					return false;
			}
			return true;
		}

		/** @brief Whether the sun turned by less than about a texel at the slice's edge since the map was drawn. */
		bool SameSun(const Map& a_map, const RE::NiPoint3& a_axis)
		{
			const float turn = a_map.texel / a_map.radius;
			return 1.0f - a_axis.Dot(AxesOf(a_map.rotation).view) <= 0.5f * turn * turn;
		}

		/** @brief The planes that keep the casters of the map's box: its sides and its far plane. None toward the sun, where casters are flattened. */
		ShadowCameras::Planes BoxPlanes(const Axes& a_light, const Range& a_box)
		{
			ShadowCameras::Planes planes;
			std::uint32_t count = 0;
			const auto keep = [&](const RE::NiPoint3& a_axis, float a_sign, float a_offset) {
				planes.plane[count] = { a_axis.x * a_sign, a_axis.y * a_sign, a_axis.z * a_sign, a_offset * a_sign };
				planes.mask |= 1u << count++;
			};
			keep(a_light.right, 1.0f, a_box.low[0]);
			keep(a_light.right, -1.0f, a_box.high[0]);
			keep(a_light.up, 1.0f, a_box.low[1]);
			keep(a_light.up, -1.0f, a_box.high[1]);
			keep(a_light.view, -1.0f, a_box.high[2]);
			return planes;
		}

		/** @brief Places a cascade's map for the slice a_slice around a_centre: the box, its camera and its light transform. */
		void Place(Map& a_map, const Sun::SunFrame::Fit& a_fit, std::size_t a_cascade, const Range& a_slice, const RE::NiPoint3& a_centre, float a_radius)
		{
			const auto& fitted = a_fit.cascades[a_cascade];
			const auto light = AxesOf(fitted.world.rotate);
			const float half = a_radius * (1.0f + kMargin);
			const float texel = 2.0f * half / static_cast<float>(a_fit.resolution);
			// Whole texels, so a texel covers the same ground at every redraw.
			const auto snap = [&](float a_value) { return std::floor(a_value / texel + 0.5f) * texel; };
			const float u = snap(a_centre.Dot(light.right)), v = snap(a_centre.Dot(light.up));
			const float depthMargin = kDepthMargin * a_radius + kDepthPad;
			a_map.box.low = { u - half, v - half, a_slice.low[2] - depthMargin };
			a_map.box.high = { u + half, v + half, a_slice.high[2] + depthMargin };
			a_map.rotation = fitted.world.rotate;
			a_map.radius = a_radius;
			a_map.texel = texel;
			// The fitted camera's place along the sun, or further back if the box reaches past it.
			const float eye = (std::min)(fitted.world.translate.Dot(light.view), a_map.box.low[2] - fitted.minNear);
			RE::NiTransform world = fitted.world;
			world.translate = light.right * u + light.up * v + light.view * eye;
			RE::NiFrustum frustum = fitted.frustum;
			frustum.fLeft = -half;
			frustum.fRight = half;
			frustum.fTop = half;
			frustum.fBottom = -half;
			frustum.fNear = a_map.box.low[2] - eye;
			frustum.fFar = a_map.box.high[2] - eye;
			const auto resolution = static_cast<std::int32_t>(a_fit.resolution);
			a_map.camera = {};
			ShadowCameras::CameraMatrices(world, frustum, { 0.0f, 1.0f, 1.0f, 0.0f }, a_map.camera);
			ShadowCameras::FrustumPlanes(frustum, world, a_map.camera.frustum);
			a_map.camera.caster = BoxPlanes(light, a_map.box);
			a_map.camera.wholeBox = true;
			a_map.camera.valid = true;
			a_map.transform = ShadowCameras::LightTransform(world, frustum, { 0, resolution, resolution, 0 }, false, a_fit.resolution, a_fit.resolution);
		}

		/** @brief Whether the last render frame's shadow epoch drew cascade a_cascade of a_light. */
		bool DrewLast(const RE::BSShadowLight* a_light, std::uint32_t a_cascade)
		{
			for (const auto& view : ShadowViews::Rendered().All())
				if (view.kind == ShadowViews::Kind::Directional && !view.focus && view.light == a_light && view.descriptor == a_cascade)
					return view.drawn;
			return false;
		}
	}

	void SetSunReuse(bool a_on) { On().store(a_on, std::memory_order_relaxed); }

	void ForgetSunMaps()
	{
		for (auto& map : Maps().maps)
			map.valid = map.drawing = false;
	}

	SunReuse ReuseSun(const RE::BSShadowLight* a_light, const Snapshot::CameraView& a_drawn, Sun::SunFrame& a_board, CascadeTransforms& a_transforms,
		std::uint32_t a_transformCount)
	{
		SunReuse result;
		auto& state = Maps();
		const auto& fit = a_board.fit;
		const auto& snapshot = Snapshot::Current();
		// A shot set of the sun trace marks the maps' casters with bits that change every frame.
		if (!On().load(std::memory_order_relaxed) || !snapshot || snapshot->interior || !a_drawn.valid || a_drawn.frustum.bOrtho || !fit.valid || !fit.resolution ||
			SceneRenderer::IndirectDraws::ShadowTraceBits() != 0) {
			ForgetSunMaps();
			return result;
		}
		for (std::uint32_t i = 0; i < state.maps.size(); ++i)
			if (std::exchange(state.maps[i].drawing, false))
				state.maps[i].valid = DrewLast(a_light, i);
		using enum Snapshot::Event;
		const bool jumped = state.snapshot != snapshot->id && (snapshot->events.Has(LoadStarted) || snapshot->events.Has(FirstAfterLoad) || snapshot->events.Has(Teleport));
		state.snapshot = snapshot->id;
		if (jumped || state.light != a_light || state.resolution != fit.resolution)
			ForgetSunMaps();
		state.light = a_light;
		state.resolution = fit.resolution;

		const std::uint32_t count = (std::min)({ a_board.count, a_transformCount, static_cast<std::uint32_t>(state.maps.size()) });
		std::array<Range, 3> slices{};
		std::array<bool, 3> reusable{};
		bool redraw = false;  // a far cascade is drawn this frame
		for (std::uint32_t i = 1; i < count; ++i) {
			auto& map = state.maps[i];
			const auto light = AxesOf(fit.cascades[i].world.rotate);
			// The slice is measured along the axes of the box it is tested against.
			slices[i] = SliceRange(a_drawn, map.valid ? AxesOf(map.rotation) : light, fit.start[i], fit.end[i]);
			reusable[i] = a_board.cascades[i].valid && map.valid && Covers(map, slices[i]) && SameSun(map, light.view);
			redraw |= !reusable[i];
		}
		for (std::uint32_t i = 1; i < state.maps.size(); ++i) {
			auto& map = state.maps[i];
			if (i >= count || !a_board.cascades[i].valid) {
				map.valid = false;
				continue;
			}
			// A cascade whose frames just ran out waits one frame when another is drawn in this one.
			if (reusable[i] && (map.frames < kSunReuseFrames[i] || (redraw && map.frames == kSunReuseFrames[i]))) {
				++map.frames;
				result.reused[i] = true;
			} else {
				redraw = true;
				const auto light = AxesOf(fit.cascades[i].world.rotate);
				const auto [distance, radius] = SliceSphere(a_drawn.frustum, fit.start[i], fit.end[i]);
				Place(map, fit, i, SliceRange(a_drawn, light, fit.start[i], fit.end[i]), a_drawn.position + AxesOf(a_drawn.rotation).view * distance, radius);
				map.frames = 0;
				map.valid = map.drawing = true;
				result.placed[i] = true;
			}
			// The colour pass and the actors' animation test this frame's slice, which the refitted cull planes hold.
			const auto cull = a_board.cascades[i].cull;
			a_board.cascades[i] = map.camera;
			a_board.cascades[i].cull = cull;
			a_transforms[i] = map.transform;
		}
		return result;
	}
}
