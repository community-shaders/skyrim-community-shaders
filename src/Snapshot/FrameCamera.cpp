#include "Snapshot/FrameCamera.h"

#include "Snapshot/CoreFrame.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Presented.h"
#include "Snapshot/Publication.h"
#include "Snapshot/SideEffects.h"

#include "Features/CameraLatencyFix/LateLook.h"
#include "Globals.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/Native.h"
#include "Snapshot/ShadowCameras.h"
#include "Utils/CameraAngles.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <numbers>
#include <optional>

namespace Snapshot::FrameCamera
{
	namespace
	{
		/** @brief The largest turn of the game's own that the blend spreads (radians). A sample that turns further is drawn at once. */
		constexpr double kMaxGameTurnBlend = 0.2;

		/** @brief A camera sample in the blend. */
		struct Pose
		{
			std::uint64_t id = 0;
			CameraMode mode = CameraMode::Locked;
			std::uint32_t shot = 0;
			RE::NiPoint3 position{};
			RE::NiMatrix3 rotation{};
			bool hasPivot = false;
			RE::NiPoint3 pivot{};
			RE::NiPoint3 offset{};  // the eye's from the pivot, in the camera's space
			bool hasFirstPersonEye = false;
			RE::NiPoint3 firstPersonOffset{};  // the first-person eye less the camera's position, in world space
			float heading = 0.0f;              // radians
			// CameraSample::gameTurn, unwrapped along a run of poses that look input turns in the same way. Run 0: the camera does not follow look input.
			std::uint64_t turnRun = 0;
			std::array<double, 2> gameTurn{};
			bool freeRotation = false, mounted = false;
		};

		/** @brief Presented's traits. A change of camera mode or of a killcam's shot breaks, as does a jump the events missed. */
		struct PoseTraits
		{
			static void Lerp(const Pose& a_a, const Pose& a_b, float a_t, Pose& a_out);
			static bool Discontinuous(const Pose& a_a, const Pose& a_b);
		};

		struct RenderCamera
		{
			globals::FrameBufferCache main{};  // jittered, for the world passes
			globals::FrameBufferCache post{};  // unjittered, for the post chain and what draws after it
			std::array<float, 2> jitter{};
			bool pastUpscale = false;
			std::uint64_t builtFrame = 0;
			bool built = false;
			bool wrote = false;  // the blocks hold a camera this render frame
			Previous last{};
			bool haveLast = false;
			// Taken once a render frame, with bodyTurn and the first-person eye.
			CameraView drawn{};
			Presented<Pose, PoseTraits, 4> poses;
			std::uint64_t poseEpoch = 0;
			std::uint64_t turnRuns = 0;
			BodyTurn bodyTurn{};
			bool hasFirstPersonEye = false;
			RE::NiPoint3 firstPersonEye{};
		};

		RenderCamera& Render()
		{
			static RenderCamera camera;
			return camera;
		}

		void SetMatrices(const DCLF::ShadowCameras::Camera& a_matrices, CameraView& a_view)
		{
			a_view.view = a_matrices.view;
			a_view.proj = a_matrices.proj;
			a_view.viewProj = a_matrices.viewProj;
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
		SetMatrices(matrices, a_view);
	}

	void Derive(CameraView& a_view)
	{
		RE::NiTransform world;
		world.rotate = a_view.rotation;
		world.translate = a_view.position;
		world.scale = 1.0f;
		std::array<float, 4> port;
		static_assert(sizeof(port) == sizeof(a_view.port));
		std::memcpy(port.data(), &a_view.port, sizeof(port));
		DCLF::ShadowCameras::Camera matrices;
		DCLF::ShadowCameras::CameraMatrices(world, a_view.frustum, port, matrices);
		SetMatrices(matrices, a_view);
		UpdateWorldToCam(a_view);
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
		transposed(16, a_previous ? a_previous->viewProjUnjittered : std::array<float, 16>{});
		// The engine writes the unjittered inverse to c20, before the projection. c36 has the jittered projection's inverse.
		transposed(20, Inverse(a_proj));
		transposed(24, a_proj);
		transposed(28, Inverse(a_view));
		transposed(32, Inverse(viewProj));
		transposed(36, Inverse(proj));
		const auto storeEye = [&](std::uint32_t a_register, const RE::NiPoint3& a_position) {
			const float row[4] = { a_position.x, a_position.y, a_position.z, 0.0f };
			std::memcpy(a_out + a_register * 4, row, sizeof(row));
		};
		storeEye(40, a_eye);
		storeEye(41, a_previous ? a_previous->eye : RE::NiPoint3{});
	}

	void WriteFullSizeRatios(float a_clampOffset, float* a_out)
	{
		const float c43[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		const float c44[4] = { 1.0f, 1.0f, 1.0f - a_clampOffset, 1.0f - a_clampOffset };
		std::memcpy(a_out + 43 * 4, c43, sizeof(c43));
		std::memcpy(a_out + 44 * 4, c44, sizeof(c44));
	}

	namespace
	{
		RE::NiPoint3 Lerp(const RE::NiPoint3& a_a, const RE::NiPoint3& a_b, float a_t) { return a_a + (a_b - a_a) * a_t; }

		float WrapAngle(float a_angle) { return std::remainder(a_angle, 2.0f * std::numbers::pi_v<float>); }

		/** @brief a_d's components along the rotation's columns. */
		RE::NiPoint3 ToCamera(const RE::NiMatrix3& a_r, const RE::NiPoint3& a_d)
		{
			const auto& r = a_r.entry;
			return { r[0][0] * a_d.x + r[1][0] * a_d.y + r[2][0] * a_d.z, r[0][1] * a_d.x + r[1][1] * a_d.y + r[2][1] * a_d.z,
				r[0][2] * a_d.x + r[1][2] * a_d.y + r[2][2] * a_d.z };
		}

		void PoseTraits::Lerp(const Pose& a_a, const Pose& a_b, float a_t, Pose& a_out)
		{
			a_out.id = a_b.id;
			a_out.mode = a_b.mode;
			a_out.shot = a_b.shot;
			a_out.position = FrameCamera::Lerp(a_a.position, a_b.position, a_t);
			if (a_b.mode == CameraMode::Locked)
				Util::CameraAngles::Blend(a_a.rotation.entry, a_b.rotation.entry, a_t, a_out.rotation.entry);
			else
				a_out.rotation = a_b.rotation;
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
			return a_a.mode != a_b.mode || a_a.shot != a_b.shot || a_a.position.GetSquaredDistance(a_b.position) > kJumpDistance * kJumpDistance;
		}

		Pose PoseOf(const CameraSample& a_sample)
		{
			Pose pose;
			pose.id = a_sample.id;
			pose.mode = a_sample.mode;
			pose.shot = a_sample.shot;
			pose.position = a_sample.view.position;
			pose.rotation = a_sample.view.rotation;
			pose.heading = Util::CameraAngles::Heading(a_sample.view.rotation.entry);
			pose.hasPivot = a_sample.hasPivot;
			pose.pivot = a_sample.pivot;
			if (a_sample.hasPivot)
				pose.offset = ToCamera(a_sample.view.rotation, a_sample.view.position - a_sample.pivot);
			pose.hasFirstPersonEye = a_sample.hasFirstPersonEye;
			pose.firstPersonOffset = a_sample.firstPersonEye - a_sample.view.position;
			pose.gameTurn = a_sample.gameTurn;
			pose.freeRotation = a_sample.freeRotation;
			pose.mounted = a_sample.mounted;
			return pose;
		}

		/** @brief Adds a_sample unless an equal or newer one is held. Its game turn continues the newest pose's run, or starts one. */
		void AddPose(RenderCamera& a_render, const CameraSample& a_sample)
		{
			auto& poses = a_render.poses;
			if (!a_sample.valid || (poses.Count() && a_sample.id <= poses.Newest().id))
				return;
			auto pose = PoseOf(a_sample);
			if (a_sample.followsLook) {
				if (poses.Count()) {
					const auto& newest = poses.Newest();
					const double heading = std::remainder(pose.gameTurn[0] - newest.gameTurn[0], 2.0 * std::numbers::pi), elevation = pose.gameTurn[1] - newest.gameTurn[1];
					if (newest.turnRun && newest.mode == pose.mode && newest.freeRotation == pose.freeRotation && newest.mounted == pose.mounted &&
						std::hypot(heading, elevation) <= kMaxGameTurnBlend) {
						pose.turnRun = newest.turnRun;
						pose.gameTurn[0] = newest.gameTurn[0] + heading;
					}
				}
				if (!pose.turnRun)
					pose.turnRun = ++a_render.turnRuns;
			}
			poses.Push(PresentationClock::MainTime(a_sample), pose);
		}

		/** @brief a_rotation turned by a_elevation about its own right axis, then by a_yaw about world up (radians, positive right and up). */
		RE::NiMatrix3 Turn(const RE::NiMatrix3& a_rotation, float a_yaw, float a_elevation)
		{
			RE::NiMatrix3 turn;
			CameraLatency::LookMath::TurnMatrix(a_rotation.entry, a_yaw, a_elevation, turn.entry);
			return turn * a_rotation;
		}

		/**
		 * @brief The snapshot's camera at the main clock's presentation time, or nothing when that is the newest sample. a_behind gets the turn of the
		 * game's own that the newest sample holds beyond that time.
		 */
		std::optional<Pose> Blend(RenderCamera& a_render, const FrameSnapshot& a_snapshot, std::array<double, 2>& a_behind)
		{
			const auto& frame = PresentationClock::Current();
			auto& poses = a_render.poses;
			if (!frame.active || frame.epoch != a_render.poseEpoch) {
				poses.Clear();
				a_render.poseEpoch = frame.epoch;
			}
			if (!frame.active)
				return {};
			const auto& now = GameCameraAccess::Sample(a_snapshot);
			if (!a_snapshot.events.breaksHistory)
				AddPose(a_render, GameCameraAccess::PreviousSample(a_snapshot));
			AddPose(a_render, now);
			if (poses.Count() < 2 || poses.Newest().id != now.id)
				return {};
			Pose blended;
			float alpha = 1.0f;
			const bool atNewest = poses.Evaluate(frame.present[static_cast<std::size_t>(PresentationClock::Clock::Main)], true, blended, &alpha);
			PresentationClock::NoteCameraAlpha(alpha);
			if (atNewest)
				return {};
			if (const auto& newest = poses.Newest(); newest.turnRun && newest.turnRun == blended.turnRun) {
				const std::array behind{ newest.gameTurn[0] - blended.gameTurn[0], newest.gameTurn[1] - blended.gameTurn[1] };
				if (std::hypot(behind[0], behind[1]) <= kMaxGameTurnBlend)
					a_behind = behind;
			}
			return blended;
		}

		/** @brief Once a render frame, so every reader of View() sees one camera. */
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
			const auto& sample = GameCameraAccess::Sample(*snapshot);
			a_drawn = sample.view;
			if (!sample.view.valid)
				return;
			std::array<double, 2> behind{};
			const auto blended = Blend(a_render, *snapshot, behind);
			const Pose pose = blended ? *blended : PoseOf(sample);
			const auto look = CameraLatency::LateLook::Correction(*snapshot, historyBreak, static_cast<float>(-behind[1]));
			const bool orbits = sample.mode == CameraMode::ThirdPerson && sample.hasPivot && pose.hasPivot;
			if (blended || look) {
				// The game's own turning is spread over the blend, while look input's is drawn at once. Both are one turn (LookMath::TurnMatrix).
				const auto input = look.value_or(CameraLatency::LookMath::Angles{});
				a_drawn.rotation = sample.mode == CameraMode::Locked ? pose.rotation :
				                                                       Turn(sample.view.rotation, static_cast<float>(input.yaw - behind[0]), static_cast<float>(input.elevation - behind[1]));
				// Around the pivot in the camera's space, so the boom keeps its length and the camera stays behind the player however the view turned.
				a_drawn.position = orbits ? pose.pivot + a_drawn.rotation * pose.offset : pose.position;
				Derive(a_drawn);
			}
			if (sample.mode == CameraMode::FirstPerson && sample.hasFirstPersonEye) {
				a_render.hasFirstPersonEye = true;
				a_render.firstPersonEye = a_drawn.position + (pose.hasFirstPersonEye ? pose.firstPersonOffset : sample.firstPersonEye - sample.view.position);
			}
			SideEffects::PostDrawnView(*snapshot, a_drawn);
			PresentationClock::RecordRender(*snapshot, historyBreak, a_drawn.position);
			// The body turns by the difference about the pivot the camera orbits (BodyTurn).
			if (orbits && !historyBreak && sample.followsLook && !sample.freeRotation && !sample.mounted) {
				a_render.bodyTurn.valid = true;
				a_render.bodyTurn.yaw = WrapAngle(Util::CameraAngles::Heading(a_drawn.rotation.entry) - pose.heading);
				a_render.bodyTurn.pivot = pose.pivot;
			}
		}

		bool WriteMain(const CameraView& a_drawn, std::array<float, 2> a_jitter, const Previous& a_last, bool a_haveLast, globals::FrameBufferCache& a_out)
		{
			const auto& snapshot = Current();
			if (!snapshot || !a_drawn.valid)
				return false;
			auto* out = reinterpret_cast<float*>(&a_out.data);
			// The first render has no previous camera, so it takes its own and starts without motion.
			const Previous self{ a_drawn.viewProj, a_drawn.position };
			// Shaders take the eye at the origin of camera-relative space, so it must be where the camera is drawn.
			WriteCamera(a_drawn.view, a_drawn.proj, a_drawn.viewProj, a_drawn.position, a_jitter, a_haveLast ? &a_last : &self, out);
			WriteFullSizeRatios(Core().drClampOffset, out);
			// The inverse of fGamma in x, and 1 in y for the world view (0 in first person).
			a_out.data.FrameParams = float4{ Core().inverseGamma, 1.0f, 0.0f, 0.0f };
			return true;
		}

		void Build(std::array<float, 2> a_jitter)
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
			render.pastUpscale = false;
			render.wrote = WriteMain(render.drawn, a_jitter, render.last, render.haveLast, render.main);
			if (render.wrote) {
				WriteMain(render.drawn, {}, render.last, render.haveLast, render.post);
				return;
			}
			// No camera before the first world. The rest is valid, so a shader does not divide by the ratios of a block never written.
			for (auto* block : { &render.main, &render.post }) {
				WriteFullSizeRatios(Core().drClampOffset, reinterpret_cast<float*>(&block->data));
				block->data.FrameParams = float4{ Core().inverseGamma, 1.0f, 0.0f, 0.0f };
			}
		}

		/** @brief A frame without Main::UpdateJitter (a menu over the world, the main menu) draws without jitter. */
		RenderCamera& Built()
		{
			auto& render = Render();
			if (!render.built || render.builtFrame != Snapshot::Render().frame) {
				// Another thread gets the blocks as they stand, since a build would rewrite what the render thread draws from.
				if (!FrameAnchors::IsRenderOwner()) {
					static std::atomic<bool> s_logged{ false };
					if (!s_logged.exchange(true, std::memory_order_relaxed))
						logger::error(
							"[Snapshot] the frame camera was read off the render thread before its render frame built it; the reader gets the last "
							"frame's camera (logged once)");
					return render;
				}
				Build({});
			}
			return render;
		}
	}

	void BeginRender(std::array<float, 2> a_jitter)
	{
		Build(a_jitter);
	}

	void OnPastUpscale()
	{
		if (!FrameAnchors::IsRenderOwner())
			return;
		Built().pastUpscale = true;
	}

	bool PastUpscale() { return (FrameAnchors::IsRenderOwner() ? Built() : Render()).pastUpscale; }

	const globals::FrameBufferCache& Main() { return Built().main; }

	const globals::FrameBufferCache& Post() { return Built().post; }

	const CameraView& View() { return Built().drawn; }

	RE::NiPoint3 DrawnEye()
	{
		const auto& eye = Main().GetCameraPosAdjust();
		return { eye.x, eye.y, eye.z };
	}

	bool FirstPersonEye(RE::NiPoint3& a_out)
	{
		const auto& render = Built();
		if (!render.drawn.valid || !render.hasFirstPersonEye)
			return false;
		a_out = render.firstPersonEye;
		return true;
	}

	const BodyTurn& PlayerBodyTurn() { return Built().bodyTurn; }

	std::array<float, 16> RowMajor(const void* a_blockMatrix)
	{
		std::array<float, 16> m, out;
		std::memcpy(m.data(), a_blockMatrix, sizeof(m));
		StoreTransposed(m, out.data());
		return out;
	}

	std::array<float, 2> Jitter() { return Render().jitter; }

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
		// The rotation's columns are the camera's forward, up and right. Each row is a combination of the axes, then a constant.
		const auto& r = a_view.rotation.entry;
		const auto& f = a_view.frustum;
		const auto& e = a_view.position;
		const float forward[3]{ r[0][0], r[1][0], r[2][0] }, up[3]{ r[0][1], r[1][1], r[2][1] }, right[3]{ r[0][2], r[1][2], r[2][2] };
		const float width = 1.0f / (f.fRight - f.fLeft), height = 1.0f / (f.fTop - f.fBottom), range = 1.0f / (f.fFar - f.fNear);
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
		// NiRect's fields are protected.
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
