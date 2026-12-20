#include "Snapshot/FrameCamera.h"

#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/MotionTrace.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Presented.h"
#include "Snapshot/Publication.h"
#include "Snapshot/SideEffects.h"
#include "StallProbe.h"

#include "Features/CameraLatencyFix/LateLook.h"
#include "Snapshot/ShadowCameras.h"
#include "Globals.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Frame/Variables.h"
#include "Utils/CameraAngles.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <numbers>

namespace Snapshot::FrameCamera
{
	namespace
	{
		/** @brief A camera sample the blend holds, with its game-driven turn (LateLook::LookCamera::gameTurn; run 0: unknown). */
		struct Pose
		{
			std::uint64_t id = 0;
			CameraMode mode = CameraMode::Locked;
			RE::NiPoint3 position{};
			RE::NiMatrix3 rotation{};
			bool hasPivot = false;
			RE::NiPoint3 pivot{};
			RE::NiPoint3 offset{};  // third person: the eye's offset from the pivot in the camera's space
			bool hasFirstPersonEye = false;
			RE::NiPoint3 firstPersonOffset{};  // first person: the first-person eye less the camera's position, in world space
			float heading = 0.0f;   // the camera's heading (radians), lerped the short way round
			std::uint64_t turnRun = 0;
			std::array<double, 2> gameTurn{};  // heading, elevation
		};

		/**
		* @brief The camera's Presented traits: position, pivot, offset, heading and game turn lerp, rotation slerps, and a run stays only when
		* both samples are in it. A change of camera mode, or a step further than kMaxBlendDistance (a jump the events missed), breaks.
		*/
		struct PoseTraits
		{
			static void Lerp(const Pose& a_a, const Pose& a_b, float a_t, Pose& a_out);
			static bool Discontinuous(const Pose& a_a, const Pose& a_b);
		};

		/** @brief The render side's frame camera. Render owner. */
		struct RenderCamera
		{
			globals::FrameBufferCache main{};  // jittered: the world passes
			globals::FrameBufferCache post{};  // unjittered: the post chain and what draws after it
			std::array<float, 2> jitter{};
			Ratios ratios{};              // BeginRender's: the world passes' dynamic resolution
			bool fullResolution = false;  // OnFullResolution ran this render frame
			bool locked = true;           // the frame draws at full size now (Resolution::locked)
			std::uint64_t builtFrame = 0;
			bool built = false;
			bool wrote = false;  // the blocks hold a camera this render frame
			// What the last render frame drew: the previous camera of the next one.
			Previous last{};
			bool haveLast = false;
			// The render frame's main camera: the snapshot's, placed by the presentation blend and turned by late look (Camera Latency
			// Fix). Taken once a render frame.
			CameraView drawn{};
			// The camera samples the blend pairs on the main clock, oldest first: each adopted snapshot's camera and the one before it.
			Presented<Pose, PoseTraits, 4> poses;
			std::uint64_t poseEpoch = 0;
			// The render frame's turn of the player's body (PlayerBodyTurn). Taken with the drawn camera.
			BodyTurn bodyTurn{};
			// The render frame's first-person eye (FirstPersonEye). Taken with the drawn camera.
			bool hasFirstPersonEye = false;
			RE::NiPoint3 firstPersonEye{};
			// Pin(): the camera every render frame draws from while pinned, taken from the first pinned frame.
			bool pinned = false;
			CameraView pin{};
		};

		std::atomic<bool> g_pinRequested{ false };

		RenderCamera& Render()
		{
			static RenderCamera camera;
			return camera;
		}
	}

	void Capture(const RE::NiCamera& a_camera, CameraView& a_view)
	{
		auto& camera = const_cast<RE::NiCamera&>(a_camera);
		a_view.valid = true;
		std::memcpy(a_view.worldToCam, camera.GetRuntimeData().worldToCam, sizeof(a_view.worldToCam));
		a_view.position = camera.world.translate;
		a_view.rotation = camera.world.rotate;
		a_view.frustum = camera.GetRuntimeData2().viewFrustum;
		a_view.port = camera.GetRuntimeData2().port;
		DCLF::ShadowCameras::Camera matrices;
		DCLF::ShadowCameras::CameraMatrices(a_camera, matrices);
		a_view.view = matrices.view;
		a_view.proj = matrices.proj;
		a_view.viewProj = matrices.viewProj;
	}

	std::array<float, 16> Inverse(const std::array<float, 16>& a_m)
	{
		std::array<double, 16> m{}, inv{};
		for (std::uint32_t i = 0; i < 16; ++i)
			m[i] = a_m[i];
		inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
		inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
		inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
		inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
		inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
		inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
		inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
		inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
		inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
		inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
		inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
		inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
		inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
		inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
		inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
		inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
		const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
		std::array<float, 16> out{};
		if (det == 0.0)
			return out;
		for (std::uint32_t i = 0; i < 16; ++i)
			out[i] = static_cast<float>(inv[i] / det);
		return out;
	}

	void WriteCamera(const std::array<float, 16>& a_view, const std::array<float, 16>& a_proj, const std::array<float, 16>& a_viewProj, const RE::NiPoint3& a_eye,
		std::array<float, 2> a_jitter, const Previous* a_previous, float* a_out)
	{
		auto transposed = [&](std::uint32_t a_register, const std::array<float, 16>& a_m) { StoreTransposed(a_m, a_out + a_register * 4); };
		auto proj = a_proj;
		auto viewProj = a_viewProj;
		if (a_jitter[0] != 0.0f || a_jitter[1] != 0.0f) {
			proj[8] += a_jitter[0];
			proj[9] += a_jitter[1];
			viewProj = DCLF::ShadowCameras::Multiply(a_view, proj);
		}
		transposed(0, a_view);
		transposed(4, proj);
		transposed(8, viewProj);
		transposed(12, a_viewProj);  // CameraViewProjUnjittered
		if (a_previous)
			transposed(16, a_previous->viewProjUnjittered);
		else
			std::memset(a_out + 16 * 4, 0, 4 * 4 * sizeof(float));
		// c20 is the unjittered projection's inverse and c24 the unjittered projection: the reverse of FrameBuffer.hlsli's names, as
		// the engine writes them. c36 is the jittered projection's inverse.
		transposed(20, Inverse(a_proj));
		transposed(24, a_proj);
		transposed(28, Inverse(a_view));
		transposed(32, Inverse(viewProj));
		transposed(36, Inverse(proj));
		a_out[160] = a_eye.x;
		a_out[161] = a_eye.y;
		a_out[162] = a_eye.z;
		a_out[163] = 0.0f;
		if (a_previous) {
			a_out[164] = a_previous->eye.x;
			a_out[165] = a_previous->eye.y;
			a_out[166] = a_previous->eye.z;
		} else {
			a_out[164] = a_out[165] = a_out[166] = 0.0f;
		}
		a_out[167] = 0.0f;
	}

	void WriteRatios(const Ratios& a_ratios, float a_clampOffset, float* a_out)
	{
		const float w = a_ratios.width, h = a_ratios.height, pw = a_ratios.previousWidth, ph = a_ratios.previousHeight;
		const float c43[4] = { w, h, pw, ph };
		const float c44[4] = { 1.0f / w, 1.0f / h, w - a_clampOffset, pw - a_clampOffset };
		std::memcpy(a_out + 43 * 4, c43, sizeof(c43));
		std::memcpy(a_out + 44 * 4, c44, sizeof(c44));
	}

	bool Owned()
	{
		return RenderGraph::Engine::DrivesFrame();
	}

	namespace
	{
		// A pair further apart than this is a jump the events missed: the newest is drawn.
		constexpr float kMaxBlendDistance = kJumpDistance;

		RE::NiPoint3 Lerp(const RE::NiPoint3& a_a, const RE::NiPoint3& a_b, float a_t)
		{
			return a_a + (a_b - a_a) * a_t;
		}

		float WrapAngle(float a_angle)
		{
			return std::remainder(a_angle, 2.0f * std::numbers::pi_v<float>);
		}

		/** @brief a_d in a_r's camera space: its components along the rotation's columns. */
		RE::NiPoint3 ToCamera(const RE::NiMatrix3& a_r, const RE::NiPoint3& a_d)
		{
			const auto& r = a_r.entry;
			return { r[0][0] * a_d.x + r[1][0] * a_d.y + r[2][0] * a_d.z, r[0][1] * a_d.x + r[1][1] * a_d.y + r[2][1] * a_d.z,
				r[0][2] * a_d.x + r[1][2] * a_d.y + r[2][2] * a_d.z };
		}

		/** @brief A rotation matrix's unit quaternion (w, x, y, z). */
		std::array<float, 4> Quaternion(const RE::NiMatrix3& a_r)
		{
			const auto& m = a_r.entry;
			std::array<float, 4> q{};
			const float trace = m[0][0] + m[1][1] + m[2][2];
			if (trace > 0.0f) {
				const float s = std::sqrt(trace + 1.0f) * 2.0f;
				q = { 0.25f * s, (m[2][1] - m[1][2]) / s, (m[0][2] - m[2][0]) / s, (m[1][0] - m[0][1]) / s };
			} else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
				const float s = std::sqrt(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
				q = { (m[2][1] - m[1][2]) / s, 0.25f * s, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s };
			} else if (m[1][1] > m[2][2]) {
				const float s = std::sqrt(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
				q = { (m[0][2] - m[2][0]) / s, (m[0][1] + m[1][0]) / s, 0.25f * s, (m[1][2] + m[2][1]) / s };
			} else {
				const float s = std::sqrt(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
				q = { (m[1][0] - m[0][1]) / s, (m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, 0.25f * s };
			}
			return q;
		}

		RE::NiMatrix3 FromQuaternion(const std::array<float, 4>& a_q)
		{
			const auto [w, x, y, z] = a_q;
			RE::NiMatrix3 m;
			m.entry[0][0] = 1.0f - 2.0f * (y * y + z * z);
			m.entry[0][1] = 2.0f * (x * y - z * w);
			m.entry[0][2] = 2.0f * (x * z + y * w);
			m.entry[1][0] = 2.0f * (x * y + z * w);
			m.entry[1][1] = 1.0f - 2.0f * (x * x + z * z);
			m.entry[1][2] = 2.0f * (y * z - x * w);
			m.entry[2][0] = 2.0f * (x * z - y * w);
			m.entry[2][1] = 2.0f * (y * z + x * w);
			m.entry[2][2] = 1.0f - 2.0f * (x * x + y * y);
			return m;
		}

		RE::NiMatrix3 Slerp(const RE::NiMatrix3& a_a, const RE::NiMatrix3& a_b, float a_t)
		{
			auto a = Quaternion(a_a), b = Quaternion(a_b);
			float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
			if (dot < 0.0f) {
				for (auto& v : b)
					v = -v;
				dot = -dot;
			}
			std::array<float, 4> q;
			if (dot > 0.9995f) {
				for (std::uint32_t i = 0; i < 4; ++i)
					q[i] = a[i] + (b[i] - a[i]) * a_t;
			} else {
				const float theta = std::acos(std::clamp(dot, -1.0f, 1.0f));
				const float s = std::sin(theta);
				const float wa = std::sin((1.0f - a_t) * theta) / s, wb = std::sin(a_t * theta) / s;
				for (std::uint32_t i = 0; i < 4; ++i)
					q[i] = a[i] * wa + b[i] * wb;
			}
			const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
			for (auto& v : q)
				v /= length;
			return FromQuaternion(q);
		}

		void PoseTraits::Lerp(const Pose& a_a, const Pose& a_b, float a_t, Pose& a_out)
		{
			a_out.id = a_b.id;
			a_out.mode = a_b.mode;
			a_out.position = FrameCamera::Lerp(a_a.position, a_b.position, a_t);
			a_out.rotation = a_b.mode == CameraMode::Locked ? Slerp(a_a.rotation, a_b.rotation, a_t) : a_b.rotation;
			a_out.hasPivot = a_a.hasPivot && a_b.hasPivot;
			a_out.pivot = FrameCamera::Lerp(a_a.pivot, a_b.pivot, a_t);
			a_out.offset = FrameCamera::Lerp(a_a.offset, a_b.offset, a_t);
			a_out.hasFirstPersonEye = a_a.hasFirstPersonEye && a_b.hasFirstPersonEye;
			a_out.firstPersonOffset = FrameCamera::Lerp(a_a.firstPersonOffset, a_b.firstPersonOffset, a_t);
			a_out.heading = WrapAngle(a_a.heading + WrapAngle(a_b.heading - a_a.heading) * a_t);
			a_out.turnRun = a_a.turnRun == a_b.turnRun ? a_b.turnRun : 0;
			for (std::size_t k = 0; k < 2; ++k)
				a_out.gameTurn[k] = a_a.gameTurn[k] + (a_b.gameTurn[k] - a_a.gameTurn[k]) * a_t;
		}

		bool PoseTraits::Discontinuous(const Pose& a_a, const Pose& a_b)
		{
			const auto jump = a_b.position - a_a.position;
			return a_a.mode != a_b.mode || jump.x * jump.x + jump.y * jump.y + jump.z * jump.z > kMaxBlendDistance * kMaxBlendDistance;
		}

		/** @brief The blend's sample of a camera sample, with its game-driven turn. */
		Pose PoseOf(const CameraSample& a_sample, std::uint64_t a_turnRun, const std::array<double, 2>& a_gameTurn)
		{
			Pose pose;
			pose.id = a_sample.id;
			pose.mode = a_sample.mode;
			pose.position = a_sample.view.position;
			pose.rotation = a_sample.view.rotation;
			pose.heading = Util::CameraAngles::Heading(a_sample.view.rotation.entry);
			pose.hasPivot = a_sample.hasPivot;
			pose.pivot = a_sample.pivot;
			if (a_sample.hasPivot)
				pose.offset = ToCamera(a_sample.view.rotation, a_sample.view.position - a_sample.pivot);
			pose.hasFirstPersonEye = a_sample.hasFirstPersonEye;
			pose.firstPersonOffset = a_sample.firstPersonEye - a_sample.view.position;
			pose.turnRun = a_turnRun;
			pose.gameTurn = a_gameTurn;
			return pose;
		}

		/**
		* @brief The presentation blend of the camera: a_view, the newest snapshot's camera, is
		* placed between the two main-pass samples around the main clock's presentation time. Rotation is the newest's turned back by the
		* game-driven turn (LateLook::LookCamera::gameTurn, heading and elevation) the newest holds beyond the blended pair, so the game's
		* turns blend like the position while the look input's part stays the newest's (late look adds what came after it next; without
		* late look it steps with the snapshots). A locked state blends position and rotation. The samples are a Snapshot::Presented on
		* the main clock. a_pivot gets the blended third-person pivot for late look's orbit. a_blendedHeading gets the heading the blend
		* gives the samples, look input's part included: the newest's when it is drawn as it is. a_firstPersonOffset gets the blended
		* first-person eye's offset from the camera (left alone when the newest is drawn as it is). False when the newest is drawn as it is.
		*/
		bool Place(RenderCamera& a_render, const FrameSnapshot& a_snapshot, CameraView& a_view, RE::NiPoint3& a_pivot, bool& a_hasPivot,
			float& a_blendedHeading, RE::NiPoint3& a_firstPersonOffset)
		{
			a_hasPivot = false;
			a_blendedHeading = Util::CameraAngles::Heading(a_view.rotation.entry);
			const auto& frame = PresentationClock::Current();
			auto& poses = a_render.poses;
			if (!frame.active || frame.epoch != a_render.poseEpoch) {
				poses.Clear();
				a_render.poseEpoch = frame.epoch;
			}
			if (!frame.active)
				return false;
			// A snapshot after a jump pairs from its own camera on: its previous sample is from before the jump (it repeats without
			// HistoryBreak).
			// The game-driven turn: the previous sample's is the newest's less its step, when both are in one run.
			const auto* look = a_snapshot.Block<CameraLatency::LateLook::LookCamera>();
			const auto& now = GameCameraAccess::Sample(a_snapshot);
			const auto& before = GameCameraAccess::PreviousSample(a_snapshot);
			std::uint64_t run = 0, previousRun = 0;
			std::array<double, 2> turn{}, previousTurn{};
			if (look) {
				run = look->gameTurnRun;
				turn = look->gameTurn;
				if (look->gameTurnPrevious != 0 && look->gameTurnPrevious == before.id) {
					previousRun = run;
					previousTurn = { turn[0] - look->gameTurnStep[0], turn[1] - look->gameTurnStep[1] };
				}
			}
			// Samples go in by id: one older than the newest held is not added again.
			const auto add = [&](const CameraSample& a_sample, std::uint64_t a_run, const std::array<double, 2>& a_turn) {
				if (a_sample.valid && (!poses.Count() || a_sample.id > poses.Newest().id))
					poses.Push(PresentationClock::MainTime(a_sample), PoseOf(a_sample, a_run, a_turn));
			};
			const auto& events = a_snapshot.events;
			if (!events.Has(Event::CameraCut) && !events.Has(Event::Teleport) && !events.Has(Event::LoadStarted) && !events.Has(Event::FirstAfterLoad))
				add(before, previousRun, previousTurn);
			add(now, run, turn);
			if (poses.Count() < 2 || poses.Newest().id != now.id)
				return false;
			// The pair around the presentation time; before the oldest pair, its start.
			Pose blended;
			float alpha = 1.0f;
			const bool atNewest = poses.Evaluate(frame.present[static_cast<std::size_t>(PresentationClock::Clock::Main)], true, blended, &alpha);
			PresentationClock::NoteCameraAlpha(alpha);
			if (atNewest)
				return false;
			a_blendedHeading = blended.heading;
			// The game-driven turn at the presentation time, against the newest's: the newest rotation turns back by the difference.
			if (now.mode != CameraMode::Locked && run != 0 && blended.turnRun == run) {
				std::array<double, 2> behind{};
				for (std::size_t k = 0; k < 2; ++k)
					behind[k] = turn[k] - blended.gameTurn[k];
				const double angle = std::sqrt(behind[0] * behind[0] + behind[1] * behind[1]);
				if (angle <= CameraLatency::LateLook::kMaxGameTurnBlend && angle > 1e-7)
					a_view.rotation = CameraLatency::LateLook::Turn(a_view.rotation, static_cast<float>(-behind[0]), static_cast<float>(-behind[1]));
			}
			switch (now.mode) {
			case CameraMode::ThirdPerson:
				if (blended.hasPivot && now.hasPivot) {
					// The pivot and the eye's offset from it in each sample's camera space, placed by the newest rotation: the boom keeps
					// its length and the camera stays behind the player however the view turned.
					a_pivot = blended.pivot;
					a_hasPivot = true;
					a_view.position = a_pivot + a_view.rotation * blended.offset;
					break;
				}
				a_view.position = blended.position;
				break;
			case CameraMode::FirstPerson:
				a_view.position = blended.position;
				if (blended.hasFirstPersonEye)
					a_firstPersonOffset = blended.firstPersonOffset;
				break;
			case CameraMode::Locked:
				a_view.position = blended.position;
				a_view.rotation = blended.rotation;
				break;
			}
			// View() readers: the matrices of the placed camera (the view is camera-relative; a locked state's rotation changed).
			RE::NiTransform world;
			world.rotate = a_view.rotation;
			world.translate = a_view.position;
			world.scale = 1.0f;
			std::array<float, 4> port;
			static_assert(sizeof(port) == sizeof(a_view.port));
			std::memcpy(port.data(), &a_view.port, sizeof(port));
			DCLF::ShadowCameras::Camera matrices;
			DCLF::ShadowCameras::CameraMatrices(world, a_view.frustum, port, matrices);
			a_view.view = matrices.view;
			a_view.proj = matrices.proj;
			a_view.viewProj = matrices.viewProj;
			UpdateWorldToCam(a_view);
			return true;
		}

		/**
		* @brief Takes the render frame's main camera: the adopted snapshot's, placed by the presentation blend and turned by late look.
		* Once a render frame, so every block of the frame and every reader of View() see one camera.
		*/
		void TakeDrawn(RenderCamera& a_render, CameraView& a_drawn)
		{
			a_drawn = {};
			a_render.bodyTurn = {};
			a_render.hasFirstPersonEye = false;
			const auto& snapshot = Current();
			if (!snapshot)
				return;
			const bool historyBreak = HistoryBreak();
			PresentationClock::BeginRender(*snapshot, historyBreak);
			const auto& view = GameCameraAccess::Main(*snapshot);
			a_drawn = view;
			if (!view.valid)
				return;
			RE::NiPoint3 pivot;
			bool hasPivot = false;
			float blendedHeading = 0.0f;
			const auto& sample = GameCameraAccess::Sample(*snapshot);
			RE::NiPoint3 firstPersonOffset = sample.firstPersonEye - sample.view.position;
			Place(a_render, *snapshot, a_drawn, pivot, hasPivot, blendedHeading, firstPersonOffset);
			CameraView turned;
			if (CameraLatency::LateLook::Correct(*snapshot, historyBreak, a_drawn, turned, hasPivot ? &pivot : nullptr))
				a_drawn = turned;
			// Pin(): the first pinned frame's camera stays, so nothing the game camera does reaches the drawn one.
			if (g_pinRequested.load(std::memory_order_relaxed)) {
				if (!a_render.pinned) {
					a_render.pin = a_drawn;
					a_render.pinned = true;
				}
				a_drawn = a_render.pin;
			} else
				a_render.pinned = false;
			// Late look turns the first-person camera in place, so the eye keeps its offset from the drawn position.
			if (sample.mode == CameraMode::FirstPerson && sample.hasFirstPersonEye) {
				a_render.hasFirstPersonEye = true;
				a_render.firstPersonEye = a_drawn.position + firstPersonOffset;
			}
			SideEffects::PostDrawnView(*snapshot, a_drawn);
			MotionTrace::OnRender(*snapshot, historyBreak, a_drawn.position);
			// Look input turns the third-person player with the camera. The drawn camera holds that turn stepped (the newest snapshot's
			// and late look's), while the body's records blend: the body turns by the difference about the pivot the camera orbits.
			if (const auto* look = snapshot->Block<CameraLatency::LateLook::LookCamera>();
				!a_render.pinned && look && look->follows && look->thirdPerson && !look->freeRotation && !look->mounted && !historyBreak &&
				GameCameraAccess::Sample(*snapshot).mode == CameraMode::ThirdPerson && (hasPivot || look->orbit)) {
				a_render.bodyTurn.valid = true;
				a_render.bodyTurn.yaw = WrapAngle(Util::CameraAngles::Heading(a_drawn.rotation.entry) - blendedHeading);
				a_render.bodyTurn.pivot = hasPivot ? pivot : RE::NiPoint3{ look->pivot[0], look->pivot[1], look->pivot[2] };
			}
			if (StallProbe::On()) {
				StallProbe::OnDrawnCamera(a_drawn.rotation, a_drawn.position);
				if (const auto& sample = GameCameraAccess::Sample(*snapshot); sample.hasPivot) {
					StallProbe::OnDrawnPoint(StallProbe::WatchedPoint::CameraPivot, hasPivot ? pivot : sample.pivot);
					StallProbe::OnDrawnPoint(StallProbe::WatchedPoint::CameraPivotNewest, sample.pivot);
					StallProbe::OnDrawnPoint(StallProbe::WatchedPoint::CameraEyeNewest, sample.view.position);
				}
				// The camera's blend factor, and the lane clock's on its newest step pair.
				if (const auto& frame = PresentationClock::Current(); frame.active)
					StallProbe::OnPresentationAlpha(PresentationClock::CameraAlpha(), frame.NewestAlpha(PresentationClock::Clock::Lane));
			}
		}

		/** @brief Writes a_out from the render frame's main camera. False when it has none. */
		bool WriteMain(const CameraView& a_drawn, std::array<float, 2> a_jitter, const Ratios& a_ratios, const Previous& a_last, bool a_haveLast, globals::FrameBufferCache& a_out)
		{
			const auto& snapshot = Current();
			if (!snapshot || !a_drawn.valid)
				return false;
			// The eye (CameraPosAdjust) is the drawn camera's position: the snapshot's camera placed by the presentation blend and a late
			// look orbit. Shaders take the eye at the origin of camera-relative space (view rays from positions alone), so the eye must be
			// where the camera is drawn. Absolute records (DCLF's rows, lights, particles) are made relative to it per render.
			const auto& eye = a_drawn.position;
			const auto& view = a_drawn.view;
			const auto& viewProj = a_drawn.viewProj;
			auto* out = reinterpret_cast<float*>(&a_out.data);
			// The first render has no previous camera: its own, so it starts without motion.
			const Previous self{ viewProj, eye };
			WriteCamera(view, a_drawn.proj, viewProj, eye, a_jitter, a_haveLast ? &a_last : &self, out);
			WriteRatios(RenderGraph::Frame::Vars::WorldAtRender() ? Ratios{} : a_ratios, Core().drClampOffset, out);
			// FrameParams (c42): the inverse of fGamma in x, 1 in y for the world view (0 in first person), z and w zero.
			a_out.data.FrameParams = float4{ Core().inverseGamma, 1.0f, 0.0f, 0.0f };
			return true;
		}

		/** @brief Builds both blocks for the render frame. A new render frame first keeps what the previous one drew as its previous camera. */
		void Build(std::array<float, 2> a_jitter, const Ratios& a_ratios)
		{
			auto& render = Render();
			const auto frame = Snapshot::Render().frame;
			if (!render.built || render.builtFrame != frame)
				TakeDrawn(render, render.drawn);
			if (render.built && render.builtFrame != frame && render.wrote) {
				const auto& drawn = render.main.data;
				render.last.viewProjUnjittered = RowMajor(&drawn.CameraViewProjUnjittered);
				render.last.eye = { drawn.CameraPosAdjust.x, drawn.CameraPosAdjust.y, drawn.CameraPosAdjust.z };
				render.haveLast = true;
			}
			render.builtFrame = frame;
			render.built = true;
			render.jitter = a_jitter;
			render.ratios = a_ratios;
			render.fullResolution = false;
			// Upscaling::ConfigureUpscaling locks the frame's start: the world's dynamic resolution begins at the precipitation point.
			render.locked = true;
			render.wrote = WriteMain(render.drawn, a_jitter, a_ratios, render.last, render.haveLast, render.main);
			if (render.wrote)
				WriteMain(render.drawn, {}, a_ratios, render.last, render.haveLast, render.post);
		}

		/**
		* @brief Builds the frame's blocks if nothing did this render frame: a frame without Main::UpdateJitter (a menu over the world,
		* the main menu) draws at full resolution without jitter, as the engine's state stands after the last PostDisplay.
		*/
		RenderCamera& Built()
		{
			auto& render = Render();
			if (!render.built || render.builtFrame != Snapshot::Render().frame) {
				// Only the render owner builds. A build on another thread would rewrite the blocks the render thread is drawing from, with
				// no jitter and ratios of 1, so that frame's passes would read its render-size targets as full size. Such a read gets the
				// blocks as they stand.
				if (!FrameAnchors::IsRenderOwner()) {
					static std::atomic<bool> s_logged{ false };
					if (!s_logged.exchange(true, std::memory_order_relaxed))
						logger::error(
							"[Snapshot] the frame camera was read off the render thread before its render frame built it; the reader gets the last "
							"frame's camera (logged once)");
					return render;
				}
				Build({}, {});
			}
			return render;
		}
	}

	void BeginRender(std::array<float, 2> a_jitter, const Ratios& a_ratios)
	{
		Build(a_jitter, a_ratios);
		StallProbe::MarkRender(StallProbe::RenderMark::Camera);
	}

	void OnFullResolution(bool a_display)
	{
		if (!Owned())
			return;
		// The upscaler or Upscaling::PostDisplay set the engine back to full resolution: what draws after it reads ratios of 1.
		if (!FrameAnchors::IsRenderOwner())
			return;
		auto& render = Built();
		render.fullResolution = true;
		render.locked = true;
		if (a_display)
			render.ratios = {};
		WriteRatios({}, Core().drClampOffset, reinterpret_cast<float*>(&render.post.data));
	}

	Resolution DynamicResolution()
	{
		if (Owned()) {
			// Off the render owner (the UI's sizes on the game thread): the record as it stands, without building it.
			const auto& render = FrameAnchors::IsRenderOwner() ? Built() : Render();
			return { render.ratios, render.locked };
		}
		const auto* state = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
		if (!state)
			return {};
		const auto& data = state->GetRuntimeData();
		return { { data.dynamicResolutionWidthRatio, data.dynamicResolutionHeightRatio, data.dynamicResolutionPreviousWidthRatio,
					 data.dynamicResolutionPreviousHeightRatio },
			data.dynamicResolutionLock != 0 };
	}

	Resolution Addressing()
	{
		auto resolution = DynamicResolution();
		if (RenderGraph::Frame::Vars::WorldAtRender())
			resolution.ratios = {};
		return resolution;
	}

	bool FullResolution()
	{
		if (!Owned())
			return true;
		return (FrameAnchors::IsRenderOwner() ? Built() : Render()).fullResolution;
	}

	void SetLocked(bool a_locked)
	{
		if (Owned() && FrameAnchors::IsRenderOwner())
			Built().locked = a_locked;
	}

	LockScope::LockScope() :
		previous(DynamicResolution().locked)
	{
		SetLocked(true);
	}

	LockScope::~LockScope()
	{
		SetLocked(previous);
	}

	std::array<float, 2> ViewportRatios()
	{
		const auto& render = Built();
		if (render.fullResolution || RenderGraph::Frame::Vars::WorldAtRender())
			return { 1.0f, 1.0f };
		return { render.ratios.width, render.ratios.height };
	}

	const globals::FrameBufferCache& Main()
	{
		if (Owned())
			return Built().main;
		return CS_ENGINE_READ(BoundState, BoundState, globals::game::frameBufferCached);
	}

	const globals::FrameBufferCache& Post()
	{
		if (Owned())
			return Built().post;
		return CS_ENGINE_READ(BoundState, BoundState, globals::game::frameBufferCached);
	}

	const CameraView& View()
	{
		if (Owned())
			return Built().drawn;
		static const CameraView none{};
		const auto& snapshot = Current();
		return snapshot ? GameCameraAccess::Main(*snapshot) : none;
	}

	RE::NiPoint3 DrawnEye()
	{
		if (Owned()) {
			const auto& eye = Main().GetCameraPosAdjust();
			return { eye.x, eye.y, eye.z };
		}
		auto* shadowState = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState);
		return shadowState->GetRuntimeData().posAdjust.getEye();
	}

	void Pin(bool a_pinned)
	{
		g_pinRequested.store(a_pinned, std::memory_order_relaxed);
	}

	bool FirstPersonEye(RE::NiPoint3& a_out)
	{
		if (!Owned())
			return false;
		const auto& render = Built();
		if (!render.drawn.valid || !render.hasFirstPersonEye)
			return false;
		a_out = render.firstPersonEye;
		return true;
	}

	const BodyTurn& PlayerBodyTurn()
	{
		static const BodyTurn none{};
		return Owned() ? Built().bodyTurn : none;
	}

	std::array<float, 16> RowMajor(const void* a_blockMatrix)
	{
		const auto* m = static_cast<const float*>(a_blockMatrix);
		std::array<float, 16> out;
		for (std::uint32_t r = 0; r < 4; ++r)
			for (std::uint32_t c = 0; c < 4; ++c)
				out[r * 4 + c] = m[c * 4 + r];
		return out;
	}

	std::array<float, 2> Jitter()
	{
		return Render().jitter;
	}

	void StoreTransposed(const std::array<float, 16>& a_m, float* a_out)
	{
		for (std::uint32_t row = 0; row < 4; ++row)
			for (std::uint32_t c = 0; c < 4; ++c)
				a_out[row * 4 + c] = a_m[c * 4 + row];
	}

	Eyes EyesOf(const globals::FrameBufferCache& a_block)
	{
		const auto& data = a_block.data;
		return { { data.CameraPosAdjust.x, data.CameraPosAdjust.y, data.CameraPosAdjust.z },
			{ data.CameraPreviousPosAdjust.x, data.CameraPreviousPosAdjust.y, data.CameraPreviousPosAdjust.z } };
	}

	void UpdateWorldToCam(CameraView& a_view)
	{
		// The rotation's columns are the camera's forward, up and right.
		const auto& r = a_view.rotation.entry;
		const auto& f = a_view.frustum;
		const auto& e = a_view.position;
		const float forward[3]{ r[0][0], r[1][0], r[2][0] }, up[3]{ r[0][1], r[1][1], r[2][1] }, right[3]{ r[0][2], r[1][2], r[2][2] };
		const float width = 1.0f / (f.fRight - f.fLeft), height = 1.0f / (f.fTop - f.fBottom), range = 1.0f / (f.fFar - f.fNear);
		// Each row as a combination of the axes, then a constant: x, y, depth and w of the point in camera space.
		struct Row
		{
			float axis[3];  // weights of right, up, forward
			float constant;
		};
		std::array<Row, 4> rows;
		if (f.bOrtho) {
			rows = { { { { 2.0f * width, 0.0f, 0.0f }, -(f.fRight + f.fLeft) * width }, { { 0.0f, 2.0f * height, 0.0f }, -(f.fTop + f.fBottom) * height },
				{ { 0.0f, 0.0f, range }, -f.fNear * range }, { { 0.0f, 0.0f, 0.0f }, 1.0f } } };
		} else {
			rows = { { { { 2.0f * width, 0.0f, -(f.fRight + f.fLeft) * width }, 0.0f }, { { 0.0f, 2.0f * height, -(f.fTop + f.fBottom) * height }, 0.0f },
				{ { 0.0f, 0.0f, f.fFar * range }, -f.fFar * f.fNear * range }, { { 0.0f, 0.0f, 1.0f }, 0.0f } } };
		}
		for (std::uint32_t i = 0; i < 4; ++i) {
			const auto& row = rows[i];
			float translation = row.constant;
			for (std::uint32_t c = 0; c < 3; ++c) {
				const float m = row.axis[0] * right[c] + row.axis[1] * up[c] + row.axis[2] * forward[c];
				a_view.worldToCam[i][c] = m;
				translation -= m * (&e.x)[c];
			}
			a_view.worldToCam[i][3] = translation;
		}
	}

	bool WorldToScreen(const CameraView& a_view, const RE::NiPoint3& a_point, RE::NiPoint3& a_out, float a_epsilon)
	{
		return WorldToScreen(a_view.worldToCam, a_view.port, a_point, a_out, a_epsilon);
	}

	bool WorldToScreen(const float (&a_worldToCam)[4][4], const RE::NiRect<float>& a_port, const RE::NiPoint3& a_point, RE::NiPoint3& a_out, float a_epsilon)
	{
		const auto& m = a_worldToCam;
		const float w = std::fabs(a_point.x * m[3][0] + a_point.y * m[3][1] + a_point.z * m[3][2] + m[3][3]);
		if (!(a_epsilon < w))
			return false;
		const float inverse = 1.0f / w;
		// NiRect's fields are protected: left, right, top, bottom.
		std::array<float, 4> port;
		std::memcpy(port.data(), &a_port, sizeof(port));
		float x = a_point.y * m[0][1] + a_point.x * m[0][0] + a_point.z * m[0][2] + m[0][3];
		float y = m[1][1] * a_point.y + m[1][0] * a_point.x + m[1][2] * a_point.z + m[1][3];
		x = inverse * x;
		y = inverse * y;
		x = (port[1] - port[0]) * 0.5f * x;
		y = (port[2] - port[3]) * 0.5f * y;
		a_out.x = (port[1] + port[0]) * 0.5f + x;
		a_out.y = (port[2] + port[3]) * 0.5f + y;
		a_out.z = (m[2][1] * a_point.y + m[2][0] * a_point.x + m[2][2] * a_point.z + m[2][3]) * inverse;
		return true;
	}
}
