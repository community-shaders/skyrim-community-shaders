// The sun's inputs at native's world masks, logged when they change between world renders. A rare fresh render drew the world
// with no sunlight; in a still scene nothing here changes, so a logged line names the input that did.
//
// The sun trace is the second half of this file. A DCLF capture runs it for its window (BeginSunTrace, EndSunTrace: the
// capture's shadows folder), and CS_DCLF_SHADOW_TRACE=1 runs it for the whole session (CommunityShaders-ShadowTrace.csv and
// ShadowTrace\ beside the log). Native only: it is driven from native's world masks. It writes:
// - sun.csv, a row every few world renders and every render while a check fails:
//   - the camera the cascades were fitted to (the game half's, Shadows::Native::SunFit), the snapshot's and the drawn one (the
//     presentation blend and late look move the drawn camera away from the fitted one);
//   - each cascade's slice of the drawn view through the light transform the mask reads the map by, and of the fitted view
//     through the game half's (they differ for a cascade the refit to the drawn camera moved), as bounds in the map's texture
//     space. A receiver whose depth there is above 1 is past the map's far plane and always reads as shadowed; one outside the
//     view's rectangle reads texels the view did not draw;
//   - each cascade's map draw (the captured view's projection and viewport) against that light transform, and the mask draw's
//     constants against it;
// - a set of three shots of kSHADOW_MASK (one for a capture, one every five seconds for the switch). While a set is taken the
//   cascaded mask writes every channel (Utility.hlsl, DebugColor.x): red is the mask, green and blue what each pixel read of
//   its map, and the top left corner holds both cascades' maps whole. A caster above a cascade's near plane is drawn flattened
//   onto it; during a set its depth there carries five bits of its object slot (low, mid, high: one shot each), so a flattened
//   caster that covers a map names itself against the capture's slot table. The lighting is wrong on those renders, because
//   other readers of the mask take its other channels for their own lights.
// tools/dclf-capture-shadows.py reads a capture's shadows folder.
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/GeometryPort.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"

#include "Features/ScreenshotFeature.h"
#include "Globals.h"
#include "RenderGraph/Native/RenderScene.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/Publication.h"
#include "Utils/Switches.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace DCLF::Features::ShadowMask
{
	namespace
	{
		/** @brief What one world render's masks read of the sun. */
		struct SunInputs
		{
			std::uint64_t snapshot = 0, renderFrame = 0;
			std::uint32_t renders = 0;
			bool valid = false;
			// The scene's mask flags.
			bool sceneShadows = false, sunShadowsOff = false;
			std::int32_t keptCasters = 0;
			// The set: lights, whether the sun is kept, its values, and whether its maps were drawn.
			bool haveSet = false;
			std::uint32_t lights = 0;
			bool sunKept = false, sunDrawn = false, sunHidden = false;
			std::uint32_t sunMask = 0xFF, sunMaps = 0, sunDraws = 0;
			float sunFade = 0.0f, sunDiffuse = 0.0f;
			// The cascades the masks and Deferred read.
			bool splitsLight = false;
			std::uint32_t splitsMaps = 0, descriptors = 0, badTransforms = 0;
			float splits = 0.0f, transforms = 0.0f;
			std::int32_t target = -1;
			std::uint32_t slices = 0;
			// The mask run and the frame's light.
			std::uint32_t maskDraws = 0;
			float nearPlane = 0.0f, farPlane = 0.0f;
			float dirColour = 0.0f, dirFade = 0.0f, sunlightScale = 0.0f;
			bool noSky = false;
			// DCLF's frame globals: what picks the draws' shadow passes and their sun colour, and the mask view they bind.
			bool interior = false, loading = false, deferredShadow = false, noSunShadowDir = false, pipeline = false;
			float pipelineColour = 0.0f;
			std::uintptr_t maskView = 0;
		};

		float Sum(const float* a_values, std::size_t a_count, std::uint32_t* a_bad = nullptr)
		{
			float sum = 0.0f;
			bool bad = false;
			for (std::size_t i = 0; i < a_count; ++i) {
				bad |= !std::isfinite(a_values[i]);
				sum += std::abs(a_values[i]);
			}
			if (a_bad && (bad || sum == 0.0f))
				++*a_bad;
			return sum;
		}

		SunInputs Read(const Shadows::Native::LightSet* a_set, const Run& a_run)
		{
			SunInputs in;
			const auto& render = Snapshot::Render();
			in.renderFrame = render.frame;
			in.renders = render.rendersOfSnapshot;
			if (const auto& snapshot = Snapshot::Current()) {
				in.snapshot = snapshot->id;
				const auto& frustum = Snapshot::FrameCamera::View().frustum;
				in.nearPlane = frustum.fNear;
				in.farPlane = frustum.fFar;
			}
			const auto& scene = ::RenderGraph::Engine::Native::Scene::Current();
			in.valid = scene.valid;
			in.sceneShadows = scene.sceneShadows;
			in.sunShadowsOff = scene.sunShadowsOff;
			in.keptCasters = scene.keptCasters;
			if (a_set) {
				in.haveSet = true;
				in.lights = static_cast<std::uint32_t>(a_set->lights.size());
				const auto& sun = a_set->sun;
				in.splitsLight = sun.light != nullptr;
				in.splitsMaps = sun.maps;
				in.splits = Sum(sun.start.data(), sun.start.size()) + Sum(sun.end.data(), sun.end.size());
				in.descriptors = static_cast<std::uint32_t>(sun.descriptors.size());
				for (const auto& descriptor : sun.descriptors) {
					in.transforms += Sum(descriptor.lightTransform.data(), descriptor.lightTransform.size(), &in.badTransforms);
					in.target = descriptor.target;
					in.slices = in.slices * 4 + descriptor.slice;
				}
				if (const auto* kept = sun.light ? a_set->Find(sun.light) : nullptr) {
					in.sunKept = true;
					in.sunDrawn = Shadows::Native::DrewMaps(kept->light);
					in.sunHidden = kept->hidden;
					in.sunMask = kept->maskIndex;
					in.sunMaps = kept->maps;
					in.sunDraws = static_cast<std::uint32_t>(kept->draws.size());
					in.sunFade = kept->fade;
					in.sunDiffuse = Sum(kept->diffuse.data(), kept->diffuse.size());
				}
			}
			in.maskDraws = static_cast<std::uint32_t>(a_run.draws.size());
			const auto& core = Snapshot::Core();
			in.dirColour = std::abs(core.dirLightColor.red) + std::abs(core.dirLightColor.green) + std::abs(core.dirLightColor.blue);
			in.dirFade = core.dirLightFade;
			in.sunlightScale = core.sunlightScale;
			in.noSky = core.noSky;
			const auto& globals = FrameGlobals::Current();
			in.interior = globals.interior;
			in.loading = globals.loading;
			in.deferredShadow = globals.accumulator && globals.accumulatorDeferredShadow;
			in.noSunShadowDir = globals.noSunShadowDir != 0;
			in.maskView = reinterpret_cast<std::uintptr_t>(globals.technique.shadowMask);
			if (globals.pipeline) {
				in.pipeline = globals.pipeline->sun;
				in.pipelineColour = Sum(globals.pipeline->dirLightColor, 3);
			}
			return in;
		}

		/** @brief Whether a value moved by more than a_share of the larger magnitude. */
		bool Moved(float a_old, float a_new, float a_share)
		{
			const float scale = (std::max)(std::abs(a_old), std::abs(a_new));
			return std::abs(a_new - a_old) > a_share * scale && scale > 1e-6f;
		}

		std::string Changes(const SunInputs& a_old, const SunInputs& a_new)
		{
			std::string out;
			const auto discrete = [&](const char* a_name, auto a_was, auto a_now) {
				if (a_was != a_now)
					out += std::format(" {} {}->{}", a_name, a_was, a_now);
			};
			const auto real = [&](const char* a_name, float a_was, float a_now, float a_share) {
				if (Moved(a_was, a_now, a_share))
					out += std::format(" {} {:.4g}->{:.4g}", a_name, a_was, a_now);
			};
			discrete("valid", a_old.valid, a_new.valid);
			discrete("sceneShadows", a_old.sceneShadows, a_new.sceneShadows);
			discrete("sunShadowsOff", a_old.sunShadowsOff, a_new.sunShadowsOff);
			discrete("keptCasters", a_old.keptCasters > 0, a_new.keptCasters > 0);
			discrete("set", a_old.haveSet, a_new.haveSet);
			discrete("sunKept", a_old.sunKept, a_new.sunKept);
			discrete("sunDrawn", a_old.sunDrawn, a_new.sunDrawn);
			discrete("sunHidden", a_old.sunHidden, a_new.sunHidden);
			discrete("sunMask", a_old.sunMask, a_new.sunMask);
			discrete("sunMaps", a_old.sunMaps, a_new.sunMaps);
			discrete("sunDraws", a_old.sunDraws, a_new.sunDraws);
			discrete("splitsLight", a_old.splitsLight, a_new.splitsLight);
			discrete("splitsMaps", a_old.splitsMaps, a_new.splitsMaps);
			discrete("descriptors", a_old.descriptors, a_new.descriptors);
			discrete("badTransforms", a_old.badTransforms, a_new.badTransforms);
			discrete("target", a_old.target, a_new.target);
			discrete("slices", a_old.slices, a_new.slices);
			discrete("noSky", a_old.noSky, a_new.noSky);
			discrete("interior", a_old.interior, a_new.interior);
			discrete("loading", a_old.loading, a_new.loading);
			discrete("deferredShadow", a_old.deferredShadow, a_new.deferredShadow);
			discrete("noSunShadowDir", a_old.noSunShadowDir, a_new.noSunShadowDir);
			discrete("pipelineSun", a_old.pipeline, a_new.pipeline);
			discrete("maskView", a_old.maskView, a_new.maskView);
			real("pipelineColour", a_old.pipelineColour, a_new.pipelineColour, 0.05f);
			real("sunFade", a_old.sunFade, a_new.sunFade, 0.05f);
			real("sunDiffuse", a_old.sunDiffuse, a_new.sunDiffuse, 0.05f);
			real("splits", a_old.splits, a_new.splits, 0.05f);
			real("transforms", a_old.transforms, a_new.transforms, 0.3f);
			real("near", a_old.nearPlane, a_new.nearPlane, 0.1f);
			real("far", a_old.farPlane, a_new.farPlane, 0.1f);
			real("dirColour", a_old.dirColour, a_new.dirColour, 0.05f);
			real("dirFade", a_old.dirFade, a_new.dirFade, 0.05f);
			real("sunlightScale", a_old.sunlightScale, a_new.sunlightScale, 0.05f);
			// A mask draw count change alone is a local light coming or going; it is listed only beside another change.
			if (!out.empty() && a_old.maskDraws != a_new.maskDraws)
				out += std::format(" maskDraws {}->{}", a_old.maskDraws, a_new.maskDraws);
			return out;
		}

		SunInputs s_last;     // render thread
		std::uint32_t s_lines = 0;
		constexpr std::uint32_t kMaxLines = 400;
	}

	void WatchSun(const Shadows::Native::LightSet* a_set, const Run& a_run)
	{
		const auto now = Read(a_set, a_run);
		if (s_last.renderFrame && s_lines < kMaxLines) {
			if (const auto changes = Changes(s_last, now); !changes.empty()) {
				++s_lines;
				logger::info("[DCLF] sun watch: render {} (snapshot {}, render {} of it) after render {} (snapshot {}):{}{}", now.renderFrame, now.snapshot,
					now.renders, s_last.renderFrame, s_last.snapshot, changes, s_lines == kMaxLines ? " (last line)" : "");
			}
		}
		s_last = now;
	}
}

namespace DCLF::Features::ShadowMask
{
	namespace SunTraceImpl
	{
		using ViewTrace = SceneRenderer::IndirectDraws::ShadowViewTrace;

		std::vector<ViewTrace> views;  // render thread: the views this frame's shadow maps captured (TraceSunMaps)

		struct P3
		{
			double x = 0.0, y = 0.0, z = 0.0;
		};

		P3 Of(const RE::NiPoint3& a_p) { return { a_p.x, a_p.y, a_p.z }; }
		P3 Of(const std::array<float, 3>& a_p) { return { a_p[0], a_p[1], a_p[2] }; }
		P3 Sub(const P3& a_a, const P3& a_b) { return { a_a.x - a_b.x, a_a.y - a_b.y, a_a.z - a_b.z }; }
		double Dot(const P3& a_a, const P3& a_b) { return a_a.x * a_b.x + a_a.y * a_b.y + a_a.z * a_b.z; }
		double Length(const P3& a_a) { return std::sqrt(Dot(a_a, a_a)); }

		/** @brief The angle between two directions, in degrees. */
		double Degrees(const P3& a_a, const P3& a_b)
		{
			const double scale = Length(a_a) * Length(a_b);
			if (!(scale > 1e-12))
				return 0.0;
			return std::acos(std::clamp(Dot(a_a, a_b) / scale, -1.0, 1.0)) * (180.0 / 3.14159265358979323846);
		}

		/** @brief A point through a row-major matrix with its translation in the fourth row (the engine's camera data, a light transform). */
		std::array<double, 4> Through(const float* a_m, const P3& a_p)
		{
			std::array<double, 4> out{};
			for (std::size_t c = 0; c < 4; ++c)
				out[c] = a_p.x * a_m[c] + a_p.y * a_m[4 + c] + a_p.z * a_m[8 + c] + a_m[12 + c];
			return out;
		}

		/** @brief A point through the transpose, as VS_PerFrame holds a matrix. */
		std::array<double, 4> ThroughTransposed(const float* a_m, const P3& a_p)
		{
			std::array<double, 4> out{};
			for (std::size_t c = 0; c < 4; ++c)
				out[c] = a_p.x * a_m[c * 4] + a_p.y * a_m[c * 4 + 1] + a_p.z * a_m[c * 4 + 2] + a_m[c * 4 + 3];
			return out;
		}

		/** @brief A view camera: its eye, its forward axis, and its up and right axes scaled to the frustum's edge at distance 1. */
		struct ViewCamera
		{
			P3 eye, dir, up, right;
			double nearPlane = 0.0, farPlane = 0.0, top = 0.0, rightEdge = 0.0;
		};

		ViewCamera CameraOf(const RE::NiPoint3& a_eye, const RE::NiMatrix3& a_rotation, const RE::NiFrustum& a_frustum)
		{
			const auto& r = a_rotation.entry;
			ViewCamera camera;
			camera.eye = Of(a_eye);
			camera.dir = { r[0][0], r[1][0], r[2][0] };
			camera.up = { r[0][1] * a_frustum.fTop, r[1][1] * a_frustum.fTop, r[2][1] * a_frustum.fTop };
			camera.right = { r[0][2] * a_frustum.fRight, r[1][2] * a_frustum.fRight, r[2][2] * a_frustum.fRight };
			camera.nearPlane = a_frustum.fNear;
			camera.farPlane = a_frustum.fFar;
			camera.top = a_frustum.fTop;
			camera.rightEdge = a_frustum.fRight;
			return camera;
		}

		/** @brief The 8 corners of a_camera's frustum between view distances a_lo and a_hi, as UpdateCamera builds a cascade's. */
		std::array<P3, 8> SliceCorners(const ViewCamera& a_camera, double a_lo, double a_hi)
		{
			std::array<P3, 8> out;
			std::size_t n = 0;
			for (const double d : { a_lo, a_hi })
				for (const double su : { 1.0, -1.0 })
					for (const double sr : { 1.0, -1.0 })
						out[n++] = { a_camera.eye.x + d * (a_camera.dir.x + su * a_camera.up.x + sr * a_camera.right.x),
							a_camera.eye.y + d * (a_camera.dir.y + su * a_camera.up.y + sr * a_camera.right.y),
							a_camera.eye.z + d * (a_camera.dir.z + su * a_camera.up.z + sr * a_camera.right.z) };
			return out;
		}

		/** @brief Bounds in a map's texture space: u, v and depth. */
		struct Box
		{
			double u0 = std::numeric_limits<double>::max(), u1 = std::numeric_limits<double>::lowest();
			double v0 = std::numeric_limits<double>::max(), v1 = std::numeric_limits<double>::lowest();
			double d0 = std::numeric_limits<double>::max(), d1 = std::numeric_limits<double>::lowest();

			void Add(double a_u, double a_v, double a_d)
			{
				u0 = (std::min)(u0, a_u);
				u1 = (std::max)(u1, a_u);
				v0 = (std::min)(v0, a_v);
				v1 = (std::max)(v1, a_v);
				d0 = (std::min)(d0, a_d);
				d1 = (std::max)(d1, a_d);
			}
		};

		Box BoundsOf(const std::array<P3, 8>& a_corners, const float* a_lightTransform)
		{
			Box box;
			for (const auto& corner : a_corners) {
				const auto p = Through(a_lightTransform, corner);
				box.Add(p[0], p[1], p[2]);
			}
			return box;
		}

		/** @brief How far a_box reaches past the rectangle (in texels of a_resolution) and past the depth range 0 to 1. */
		struct Reach
		{
			double texels = 0.0, depthFar = 0.0, depthNear = 0.0;
		};

		Reach ReachOf(const Box& a_box, double a_u0, double a_u1, double a_v0, double a_v1, double a_resolution)
		{
			Reach reach;
			reach.texels = (std::max)({ a_u0 - a_box.u0, a_box.u1 - a_u1, a_v0 - a_box.v0, a_box.v1 - a_v1, 0.0 }) * a_resolution;
			reach.depthFar = (std::max)(a_box.d1 - 1.0, 0.0);
			reach.depthNear = (std::max)(-a_box.d0, 0.0);
			return reach;
		}

		/** @brief One row's cells, with the header made from the first row's names. */
		struct Row
		{
			std::string names, values;
			bool wantNames = false;

			template <class T>
			void Add(std::string_view a_name, const T& a_value)
			{
				if (wantNames) {
					if (!names.empty())
						names += ',';
					names += a_name;
				}
				if (!values.empty())
					values += ',';
				if constexpr (std::is_floating_point_v<T>)
					values += std::format("{:.9g}", a_value);
				else
					values += std::format("{}", a_value);
			}

			void Add3(std::string_view a_name, const P3& a_p)
			{
				Add(std::format("{}_x", a_name), a_p.x);
				Add(std::format("{}_y", a_name), a_p.y);
				Add(std::format("{}_z", a_name), a_p.z);
			}
		};

		/**
		 * @brief One trace: its rows' file, its shots' folder and its shot set's progress. The switch's runs until the game ends,
		 * a capture's from the capture's start to its end.
		 */
		struct State
		{
			std::FILE* file = nullptr;
			bool headerWritten = false;
			bool capture = false;    // a capture's session: one shot set, files in its folder
			bool switchOpened = false;
			std::filesystem::path directory;
			std::shared_ptr<const void> keep;  // of directory
			std::uint64_t renders = 0, rows = 0, badRenders = 0, badStreak = 0;
			bool lastBad = false;
			std::uint32_t lines = 0;
			std::uint64_t lastSerial = 0;
			// The shot set: stage 1 to 3 is the slot bits its shot carries (0: none under way).
			std::uint32_t stage = 0, set = 0;
			bool requested = false;  // the stage's shot was asked for
			bool setsDone = false;   // a capture's one set is taken
			std::chrono::steady_clock::time_point nextSet{};
			std::deque<std::filesystem::path> shots;
		};

		State state;                       // render thread
		std::atomic<bool> active{ false }; // read by the game half

		constexpr std::uint64_t kCleanEvery = 10;   // a row every this many clean renders
		constexpr std::uint64_t kBadEvery = 600;    // every render for this many failing renders in a row, then as clean ones
		constexpr std::uint32_t kMaxLogLines = 300;
		constexpr std::size_t kKeptShots = 60;      // the switch's trace keeps its newest 20 sets
		constexpr std::chrono::seconds kSetPeriod{ 5 };
		constexpr std::uint32_t kMapWatchStage = 4;  // the shot stage while the map watch is on: whole slots, no shots
		std::atomic<bool> mapWatch = false;
		// The rows of PS b0 and PS b2 the cascaded mask reads (ShadowMaskNative.cpp).
		constexpr std::uint32_t kEndSplitsRow = 2, kStartSplitsRow = 3, kShadowMapProjRow = 16;

		bool SwitchOn()
		{
			static const bool on = ::Switches::On("CS_DCLF_SHADOW_TRACE");
			return on;
		}

		void Close()
		{
			if (state.file)
				std::fclose(state.file);
			SceneRenderer::IndirectDraws::SetShadowTraceBits(0);
			const bool switchOpened = state.switchOpened;
			state = {};
			state.switchOpened = switchOpened;
		}

		/** @brief Starts a trace: rows into a_rows, shots into a_directory. */
		void Open(const std::filesystem::path& a_rows, const std::filesystem::path& a_directory, bool a_capture)
		{
			Close();
			std::error_code ec;
			std::filesystem::create_directories(a_directory, ec);
			state.directory = a_directory;
			state.capture = a_capture;
			_wfopen_s(&state.file, a_rows.c_str(), L"w");
			active.store(true, std::memory_order_release);
			logger::info("[DCLF] sun trace: on ({}); rows go to {}, shots to {}", a_capture ? "a capture" : "CS_DCLF_SHADOW_TRACE=1", a_rows.string(), a_directory.string());
		}

		/**
		 * @brief Steps the shot set: three shots of kSHADOW_MASK, each taken while the mask carries its debug channels and the
		 * flattened casters' depths carry one five-bit part of their object slot. A stage ends when its shot is saved or lost.
		 * Returns the shot asked for on this render, or empty.
		 */
		std::string StepShots()
		{
			auto& screenshots = globals::features::screenshotFeature;
			if (state.directory.empty())
				return {};
			if (MapWatchOn() || state.stage == kMapWatchStage) {
				state.stage = MapWatchOn() ? kMapWatchStage : 0;
				state.requested = false;
				SceneRenderer::IndirectDraws::SetShadowTraceBits(state.stage);
				return {};
			}
			if (state.stage == 0) {
				// The next set starts once no other scripted shot waits (a capture's own screenshot comes first).
				if (state.setsDone || screenshots.ScriptedCapturesPending() || std::chrono::steady_clock::now() < state.nextSet)
					return {};
				state.stage = 1;
				state.requested = false;
				SceneRenderer::IndirectDraws::SetShadowTraceBits(state.stage);
				return {};
			}
			if (!state.requested) {
				static constexpr std::array<const char*, 3> kPart{ "low", "mid", "high" };
				const auto name = state.capture ? std::format("mask-slots-{}.png", kPart[state.stage - 1]) : std::format("mask-{:05}-slots-{}.png", state.set, kPart[state.stage - 1]);
				const auto path = state.directory / name;
				screenshots.RequestCapture(path, 0, static_cast<std::int32_t>(kShadowMaskTarget), state.keep);
				state.requested = true;
				if (!state.capture) {
					state.shots.push_back(path);
					while (state.shots.size() > kKeptShots) {
						std::error_code ec;
						std::filesystem::remove(state.shots.front(), ec);
						state.shots.pop_front();
					}
				}
				return name;
			}
			if (screenshots.ScriptedCapturesPending())
				return {};
			state.requested = false;
			if (++state.stage > 3) {
				state.stage = 0;
				++state.set;
				state.setsDone = state.capture;
				state.nextSet = std::chrono::steady_clock::now() + kSetPeriod;
			}
			SceneRenderer::IndirectDraws::SetShadowTraceBits(state.stage);
			return {};
		}
	}

	void SetMapWatch(bool a_on) { SunTraceImpl::mapWatch.store(a_on, std::memory_order_relaxed); }

	bool MapWatchOn() { return SunTraceImpl::mapWatch.load(std::memory_order_relaxed); }

	bool SunTraceDebugChannels()
	{
		return SunTraceImpl::state.stage != 0;
	}

	void BeginSunTrace(const std::filesystem::path& a_directory, std::shared_ptr<const void> a_keep)
	{
		SunTraceImpl::Open(a_directory / "sun.csv", a_directory, true);
		SunTraceImpl::state.keep = std::move(a_keep);
	}

	bool SunTraceRecording() { return SunTraceImpl::state.capture; }

	void EndSunTrace()
	{
		using namespace SunTraceImpl;
		if (!state.capture)
			return;
		Close();
		state.switchOpened = false;
		active.store(false, std::memory_order_release);
	}

	void TraceSun(const Shadows::Native::LightSet* a_set, const Run& a_run)
	{
		using namespace SunTraceImpl;
		// The switch's trace starts at the first world masks, and again after a capture's session closed its files.
		if (SwitchOn() && !state.file && !state.capture && !std::exchange(state.switchOpened, true))
			if (const auto logDirectory = logger::log_directory())
				Open(*logDirectory / "CommunityShaders-ShadowTrace.csv", *logDirectory / "ShadowTrace", false);
		if (!state.file && state.directory.empty())
			return;
		const auto& render = Snapshot::Render();
		++state.renders;

		Row row;
		row.wantNames = !state.headerWritten;
		std::string problems;
		row.Add("render", render.frame);
		row.Add("snapshot", Snapshot::CurrentId());
		row.Add("render_of_snapshot", render.rendersOfSnapshot);
		row.Add("repeat", render.repeat ? 1 : 0);
		row.Add("ms", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count());

		const bool haveSet = a_set && a_set->sun.light;
		const auto* sunLight = haveSet ? a_set->Find(a_set->sun.light) : nullptr;
		const auto& fit = haveSet ? a_set->fit : Shadows::Native::SunFit{};
		row.Add("set", haveSet ? 1 : 0);
		row.Add("sun_kept", sunLight ? 1 : 0);
		row.Add("fit_valid", fit.valid ? 1 : 0);
		row.Add("fit_serial", fit.serial);
		row.Add("fit_new", fit.serial != state.lastSerial ? 1 : 0);
		state.lastSerial = fit.serial;
		row.Add("lights", a_set ? a_set->lights.size() : std::size_t{ 0 });
		row.Add("mask_draws", a_run.draws.size());

		// The three cameras: fitted (game half), the snapshot's, and the drawn one.
		const auto& drawnView = Snapshot::FrameCamera::View();
		const auto& mainBlock = Snapshot::FrameCamera::Main();
		const P3 adjust{ mainBlock.data.CameraPosAdjust.x, mainBlock.data.CameraPosAdjust.y, mainBlock.data.CameraPosAdjust.z };
		const ViewCamera drawn = CameraOf(drawnView.position, drawnView.rotation, drawnView.frustum);
		ViewCamera snap = drawn;
		if (const auto& snapshot = Snapshot::Current()) {
			// The game's camera itself: the diagnostic compares it with the drawn one.
			const auto& view = Snapshot::GameCameraAccess::Main(*snapshot);
			snap = CameraOf(view.position, view.rotation, view.frustum);
		}
		ViewCamera fitted = snap;
		if (fit.valid) {
			fitted.eye = Of(fit.eye);
			fitted.dir = Of(fit.dir);
			fitted.up = { fit.up[0] * fit.frustum.fTop, fit.up[1] * fit.frustum.fTop, fit.up[2] * fit.frustum.fTop };
			fitted.right = { fit.right[0] * fit.frustum.fRight, fit.right[1] * fit.frustum.fRight, fit.right[2] * fit.frustum.fRight };
			fitted.nearPlane = fit.frustum.fNear;
			fitted.farPlane = fit.frustum.fFar;
			fitted.top = fit.frustum.fTop;
			fitted.rightEdge = fit.frustum.fRight;
		}
		const double drawnFitDegrees = Degrees(drawn.dir, fitted.dir);
		const double drawnFitDistance = Length(Sub(drawn.eye, fitted.eye));
		row.Add("drawn_valid", drawnView.valid ? 1 : 0);
		row.Add3("drawn_eye", drawn.eye);
		row.Add3("drawn_dir", drawn.dir);
		row.Add("drawn_near", drawn.nearPlane);
		row.Add("drawn_far", drawn.farPlane);
		row.Add("drawn_top", drawn.top);
		row.Add("drawn_right", drawn.rightEdge);
		row.Add3("adjust", adjust);
		row.Add3("snap_eye", snap.eye);
		row.Add3("snap_dir", snap.dir);
		row.Add("snap_near", snap.nearPlane);
		row.Add("snap_far", snap.farPlane);
		row.Add("snap_top", snap.top);
		row.Add("snap_right", snap.rightEdge);
		row.Add3("fit_eye", fitted.eye);
		row.Add3("fit_dir", fitted.dir);
		row.Add3("fit_last_eye", Of(fit.lastEye));
		row.Add("fit_near", fitted.nearPlane);
		row.Add("fit_far", fitted.farPlane);
		row.Add("fit_top", fitted.top);
		row.Add("fit_right", fitted.rightEdge);
		row.Add("fit_ortho", fit.frustum.bOrtho ? 1 : 0);
		row.Add("view_shadow_distance", fit.viewShadowDistance);
		row.Add("drawn_fit_deg", drawnFitDegrees);
		row.Add("drawn_fit_units", drawnFitDistance);
		row.Add("snap_fit_deg", Degrees(snap.dir, fitted.dir));
		row.Add("snap_fit_units", Length(Sub(snap.eye, fitted.eye)));
		row.Add("drawn_snap_deg", Degrees(drawn.dir, snap.dir));
		row.Add("drawn_snap_units", Length(Sub(drawn.eye, snap.eye)));
		row.Add("adjust_drawn_units", Length(Sub(adjust, drawn.eye)));
		// The sun: the light's direction, the smoothed one the cameras took, and the smoothing's state.
		row.Add3("light_dir", Of(fit.lightDir));
		row.Add3("sun_dir", Of(fit.sunDir));
		row.Add("light_sun_deg", Degrees(Of(fit.lightDir), Of(fit.sunDir)));
		row.Add("sun_update", fit.sunUpdate);
		row.Add("sun_update_mode", fit.sunUpdateMode);

		// The mask draw of the sun: the cascaded technique writes its cascade count into EndSplitDistances.w.
		const Draw* sunDraw = nullptr;
		for (const auto& draw : a_run.draws)
			if (draw.constants.psTechnique[kEndSplitsRow][3] >= 1.0f) {
				sunDraw = &draw;
				break;
			}
		row.Add("sun_mask_draw", sunDraw ? 1 : 0);
		row.Add("shadow_global", static_cast<std::uint32_t>(FrameGlobals::Current().shadowGlobal));
		for (std::uint32_t k = 0; k < 4; ++k)
			row.Add(std::format("end_split_{}", k), sunDraw ? sunDraw->constants.psTechnique[kEndSplitsRow][k] : 0.0f);
		for (std::uint32_t k = 0; k < 4; ++k)
			row.Add(std::format("start_split_{}", k), sunDraw ? sunDraw->constants.psTechnique[kStartSplitsRow][k] : 0.0f);

		// The mask draw's other constants: ShadowSampleParam (PS b0 c1), AlphaTestRef (PS b2 c2: the cascades' biases in y and z) and
		// ShadowLightParam (c3: z is the fade's squared distance).
		for (std::uint32_t k = 0; k < 4; ++k)
			row.Add(std::format("sample_param_{}", k), sunDraw ? sunDraw->constants.psTechnique[1][k] : 0.0f);
		for (std::uint32_t k = 0; k < 4; ++k)
			row.Add(std::format("alpha_test_ref_{}", k), sunDraw ? sunDraw->constants.psGeometry[2][k] : 0.0f);
		for (std::uint32_t k = 0; k < 4; ++k)
			row.Add(std::format("light_param_{}", k), sunDraw ? sunDraw->constants.psGeometry[3][k] : 0.0f);
		const double resolution = a_set ? a_set->mask.resolution : 0.0;
		row.Add("resolution", resolution);
		const std::uint32_t maps = haveSet ? (std::min)(a_set->sun.maps, 3u) : 0u;
		row.Add("maps", maps);
		for (std::uint32_t i = 0; i < 3; ++i) {
			const auto cell = [&](std::string_view a_name) { return std::format("c{}_{}", i, a_name); };
			const bool have = i < maps && i < a_set->sun.descriptors.size();
			const Shadows::Native::MapValues none;
			const auto& descriptor = have ? a_set->sun.descriptors[i] : none;
			const float* transform = descriptor.lightTransform.data();
			const double start = have ? a_set->sun.start[i] : 0.0;
			const double end = have ? a_set->sun.end[i] : 0.0;
			row.Add(cell("start"), start);
			row.Add(cell("end"), end);
			row.Add(cell("target"), descriptor.target);
			row.Add(cell("slice"), descriptor.slice);
			// The view the shadow maps captured for this cascade: an ordinary sun view of the cascades' target at its slice.
			const ViewTrace* view = nullptr;
			if (have)
				for (const auto& candidate : views)
					if (candidate.sunView && !candidate.focus && candidate.casterClass == 0 && candidate.targetIndex == 0 && candidate.slice == descriptor.slice) {
						view = &candidate;
						break;
					}
			row.Add(cell("view"), view ? static_cast<std::int64_t>(view->viewId) : std::int64_t{ -1 });
			row.Add(cell("view_x"), view ? view->x : 0u);
			row.Add(cell("view_y"), view ? view->y : 0u);
			row.Add(cell("view_w"), view ? view->width : 0u);
			row.Add(cell("view_h"), view ? view->height : 0u);
			row.Add(cell("view_planes"), view ? view->cullPlaneMask : 0u);
			row.Add(cell("view_slot"), view ? view->slot : 0u);
			row.Add(cell("view_raster"), view ? view->rasterState : 0u);
			row.Add(cell("view_min_depth"), view ? view->minDepth : 0.0f);
			row.Add(cell("view_max_depth"), view ? view->maxDepth : 0.0f);
			row.Add3(cell("view_eye"), view ? Of(view->eye) : P3{});
			const auto& fitCascade = fit.cascades[i];
			row.Add3(cell("cam_eye"), Of(fitCascade.eye));
			row.Add(cell("cam_left"), fitCascade.frustum.fLeft);
			row.Add(cell("cam_right"), fitCascade.frustum.fRight);
			row.Add(cell("cam_top"), fitCascade.frustum.fTop);
			row.Add(cell("cam_bottom"), fitCascade.frustum.fBottom);
			row.Add(cell("cam_near"), fitCascade.frustum.fNear);
			row.Add(cell("cam_far"), fitCascade.frustum.fFar);
			row.Add(cell("port_l"), fitCascade.port[0]);
			row.Add(cell("port_r"), fitCascade.port[1]);
			row.Add(cell("port_t"), fitCascade.port[2]);
			row.Add(cell("port_b"), fitCascade.port[3]);
			row.Add(cell("units_per_texel"), fitCascade.unitsPerTexel);
			row.Add(cell("refit"), have && a_set->sun.refit[i] ? 1 : 0);
			row.Add(cell("reused"), have && a_set->sun.reused[i] ? 1 : 0);
			for (std::uint32_t k = 0; k < 16; ++k)
				row.Add(cell(std::format("lt{}", k)), transform[k]);

			Box drawnBox, fitBox;
			Reach drawnReach, fitReach;
			double drawTexels = 0.0, drawDepth = 0.0, constants = 0.0;
			if (have && drawnView.valid) {
				// The mask reads cascade i for depths past the cascade before it, and blends into it from its start.
				const double drawnLo = i == 0 ? drawn.nearPlane : start;
				const double fitLo = i == 0 ? fitted.nearPlane : start;
				const auto drawnCorners = SliceCorners(drawn, drawnLo, end);
				const auto fitCorners = SliceCorners(fitted, fitLo, end);
				// The fitted slice against the map the game half fitted to it: the engine's own reach, which the drawn slice is judged by.
				// A cascade the refit moved draws by its refitted transform; the game half's is kept beside it.
				const bool refit = a_set->sun.refit[i];
				drawnBox = BoundsOf(drawnCorners, transform);
				fitBox = BoundsOf(fitCorners, refit ? a_set->sun.fitted[i].data() : transform);
				// The rectangle the view drew, in the map's texture space. Without a view, the whole map.
				double u0 = 0.0, u1 = 1.0, v0 = 0.0, v1 = 1.0;
				if (view && resolution > 0.0) {
					u0 = view->x / resolution;
					u1 = (view->x + view->width) / resolution;
					v0 = view->y / resolution;
					v1 = (view->y + view->height) / resolution;
				}
				drawnReach = ReachOf(drawnBox, u0, u1, v0, v1, resolution);
				fitReach = ReachOf(fitBox, u0, u1, v0, v1, resolution);
				// The map draw against the light transform: each drawn corner through the view's own projection and viewport.
				if (view && view->hasViewProj && resolution > 0.0)
					for (const auto& corner : drawnCorners) {
						const auto clip = ThroughTransposed(view->viewProj.data(), Sub(corner, Of(view->eye)));
						const double w = std::abs(clip[3]) > 1e-12 ? clip[3] : 1.0;
						const double u = (view->x + (clip[0] / w * 0.5 + 0.5) * view->width) / resolution;
						const double v = (view->y + (0.5 - clip[1] / w * 0.5) * view->height) / resolution;
						const double depth = view->minDepth + clip[2] / w * (view->maxDepth - view->minDepth);
						const auto read = Through(transform, corner);
						drawTexels = (std::max)({ drawTexels, std::abs(u - read[0]) * resolution, std::abs(v - read[1]) * resolution });
						drawDepth = (std::max)(drawDepth, std::abs(depth - read[2]));
					}
				// The mask draw's constants against the light transform: ShadowMapProj[i]'s rows on positions relative to the eye.
				if (sunDraw)
					for (const auto& corner : drawnCorners) {
						const auto relative = Sub(corner, adjust);
						const auto read = Through(transform, corner);
						for (std::uint32_t r = 0; r < 3; ++r) {
							const auto& rowR = sunDraw->constants.psGeometry[kShadowMapProjRow + i * 3 + r];
							const double value = relative.x * rowR[0] + relative.y * rowR[1] + relative.z * rowR[2] + rowR[3];
							constants = (std::max)(constants, std::abs(value - read[r]) * (r < 2 ? resolution : 1.0));
						}
					}
				const auto note = [&](bool a_bad, std::string a_text) {
					if (a_bad)
						problems += std::format(" cascade {}: {};", i, a_text);
				};
				note(!view && !a_set->sun.reused[i], "no captured view draws its map");
				// The engine's own fit leaves the fitted slice a little outside (about 0.001 of the depth range and, for the last cascade,
				// some tens of texels), so the drawn slice is judged by what it adds to that.
				note(drawnReach.depthFar - fitReach.depthFar > 5e-4,
					std::format("the drawn slice is past the map's far plane by {:.5f} of its depth range (the fitted one by {:.5f}): it reads shadowed there", drawnReach.depthFar,
						fitReach.depthFar));
				note(drawnReach.texels - fitReach.texels > 4.0,
					std::format("the drawn slice is {:.1f} texels outside the view's rectangle (the fitted one {:.1f})", drawnReach.texels, fitReach.texels));
				note(fitReach.depthFar > 5e-3 || fitReach.texels > 100.0,
					std::format("the fitted slice is itself outside: {:.1f} texels, {:.5f} depth", fitReach.texels, fitReach.depthFar));
				note(drawTexels > 0.5 || drawDepth > 1e-4, std::format("the map draw and the mask's transform differ by {:.2f} texels, {:.6f} depth", drawTexels, drawDepth));
				note(constants > 0.5, std::format("the mask's constants and the light transform differ by {:.3f}", constants));
			}
			row.Add(cell("drawn_u0"), have ? drawnBox.u0 : 0.0);
			row.Add(cell("drawn_u1"), have ? drawnBox.u1 : 0.0);
			row.Add(cell("drawn_v0"), have ? drawnBox.v0 : 0.0);
			row.Add(cell("drawn_v1"), have ? drawnBox.v1 : 0.0);
			row.Add(cell("drawn_d0"), have ? drawnBox.d0 : 0.0);
			row.Add(cell("drawn_d1"), have ? drawnBox.d1 : 0.0);
			row.Add(cell("fit_u0"), have ? fitBox.u0 : 0.0);
			row.Add(cell("fit_u1"), have ? fitBox.u1 : 0.0);
			row.Add(cell("fit_v0"), have ? fitBox.v0 : 0.0);
			row.Add(cell("fit_v1"), have ? fitBox.v1 : 0.0);
			row.Add(cell("fit_d0"), have ? fitBox.d0 : 0.0);
			row.Add(cell("fit_d1"), have ? fitBox.d1 : 0.0);
			row.Add(cell("drawn_out_texels"), drawnReach.texels);
			row.Add(cell("drawn_out_far"), drawnReach.depthFar);
			row.Add(cell("drawn_out_near"), drawnReach.depthNear);
			row.Add(cell("fit_out_texels"), fitReach.texels);
			row.Add(cell("fit_out_far"), fitReach.depthFar);
			row.Add(cell("draw_vs_mask_texels"), drawTexels);
			row.Add(cell("draw_vs_mask_depth"), drawDepth);
			row.Add(cell("constants_vs_transform"), constants);
		}

		// Every view the shadow maps captured, and the sun's recorded draws: id:mode:target:slice:x:y:w:h:class:planes.
		std::string viewList;
		for (const auto& view : views)
			viewList += std::format("{}{}:{:x}:{}:{}:{}:{}:{}:{}:{}:{:x}{}", viewList.empty() ? "" : " ", view.viewId, view.renderMode, view.targetIndex, view.slice, view.x,
				view.y, view.width, view.height, view.casterClass, view.cullPlaneMask, view.focus ? ":focus" : view.sunView ? ":sun" : "");
		row.Add("views", viewList);
		std::string drawList;
		if (sunLight)
			for (const auto& draw : sunLight->draws)
				drawList += std::format("{}{}:{:x}:{}:{}:{}", drawList.empty() ? "" : " ", draw.view, draw.mode, draw.target, draw.slice, draw.clear ? "clear" : "keep");
		row.Add("sun_draws", drawList);
		row.Add("sun_drawn", sunLight && Shadows::Native::DrewMaps(sunLight->light) ? 1 : 0);

		const bool bad = !problems.empty();
		if (bad)
			++state.badRenders;
		state.badStreak = bad ? state.badStreak + 1 : 0;
		row.Add("bad", bad ? 1 : 0);
		// The shot set's state this render drew with, then its step: a shot asked for here is of a later render.
		row.Add("slot_bits", state.stage);
		row.Add("debug_channels", sunDraw && sunDraw->constants.psGeometry[0][0] < -0.5f ? 1.0f : 0.0f);
		const auto shot = StepShots();
		row.Add("shot", shot);
		std::replace(problems.begin(), problems.end(), ',', ' ');
		row.Add("problems", problems);

		if (bad != state.lastBad && state.lines < kMaxLogLines) {
			++state.lines;
			if (bad)
				logger::warn("[DCLF] sun trace: render {} (snapshot {}): {} (drawn against fitted camera: {:.3f} deg, {:.2f} units){}", render.frame, Snapshot::CurrentId(),
					problems, drawnFitDegrees, drawnFitDistance, state.lines == kMaxLogLines ? " (last line)" : "");
			else
				logger::info("[DCLF] sun trace: render {} (snapshot {}): every check holds again; {} failing renders so far", render.frame, Snapshot::CurrentId(),
					state.badRenders);
		}
		state.lastBad = bad;

		const bool everyRender = bad && state.badStreak <= kBadEvery;
		if (!state.file || !(everyRender || !shot.empty() || state.renders % kCleanEvery == 0 || !state.headerWritten))
			return;
		if (!state.headerWritten) {
			std::fputs(row.names.c_str(), state.file);
			std::fputc('\n', state.file);
			state.headerWritten = true;
		}
		std::fputs(row.values.c_str(), state.file);
		std::fputc('\n', state.file);
		std::fflush(state.file);
		++state.rows;
	}
}

namespace DCLF::Features::Shadows::Native
{
	bool SunTraceActive()
	{
		return ShadowMask::SunTraceImpl::active.load(std::memory_order_acquire) || ShadowMask::SunTraceImpl::SwitchOn();
	}

	void TraceSunMaps()
	{
		auto& views = ShadowMask::SunTraceImpl::views;
		views.clear();
		SceneRenderer::IndirectDraws::Get().TraceShadowViews(views);
	}
}
