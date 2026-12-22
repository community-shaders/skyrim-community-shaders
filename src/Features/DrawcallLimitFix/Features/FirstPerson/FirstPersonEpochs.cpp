// The first-person view's two epochs and its report lines. The depth epoch has no epoch of its own. Its passes run
// inside the main depth commit. The colour epoch runs at Main::RenderFirstPersonView's accumulator render. Render thread.

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPersonView.h"
#include "Utils/Zones.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "Snapshot/ShadowCameras.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "RenderGraph/Native/RenderScene.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/MotionTrace.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::FirstPerson
{
	namespace
	{
		// f1stPersonFarDepthRange and its ControlDriven variant, picked by RenderDepth's second argument.
		constexpr Engine::Offset kFarDepthRange{ { 388994 }, { 512174 } }, kFarDepthRangeControlDriven{ { 388997 }, { 512176 } };

		using ViewSubmit = IndirectDraws::ViewSubmit;

		// Builds VS_PerFrame (b12) for the first-person camera: the world camera's rotation at the first-person eye (DrawWorld +0x00, the
		// first-person node's position, in world space), with the first-person camera's frustum and port. The first-person eye is not the
		// world camera's position: while the player runs it trails it by about one update's step. Natively the view is the render's
		// drawn main camera (Snapshot::FrameCamera::View: the presentation blend and late look) and the eye is its drawn first-person eye
		// (Snapshot::FrameCamera::FirstPersonEye). FrameValues places the first-person members relative to the same eye, so they keep
		// their place on screen.
		bool CaptureCamera(FirstPersonFrame& a_f)
		{
			auto& f = a_f;
			ShadowCameras::Camera view;
			std::array<float, 3> eyeWorld{};
			const auto& prepared = RenderGraph::Engine::Native::Scene::Current();
			const auto& taken = prepared.firstPersonCamera;
			if (!prepared.valid || !taken.valid)
				return false;
			RE::NiTransform world = taken.world;
			eyeWorld = taken.eye;
			if (const auto& drawn = Snapshot::FrameCamera::View(); drawn.valid) {
				world.rotate = drawn.rotation;
				// The drawn first-person eye, where FrameValues places the members; the drawn camera's position when the sample has no
				// eye, as FrameValues falls back to.
				RE::NiPoint3 eye = drawn.position;
				Snapshot::FrameCamera::FirstPersonEye(eye);
				if constexpr (Snapshot::MotionTrace::kBuilt) {
					const RE::NiPoint3 local = drawn.rotation.Transpose() * (eye - drawn.position);
					Snapshot::MotionTrace::OnFirstPerson(Snapshot::MotionTrace::FirstPersonKind::View, 0, { local.x, local.y, local.z });
				}
				eyeWorld = { eye.x, eye.y, eye.z };
			}
			ShadowCameras::CameraMatrices(world, taken.frustum, taken.port, view);
			const RE::NiPoint3 eye{ eyeWorld[0], eyeWorld[1], eyeWorld[2] };
			// The rows were sampled before the first-person shift, so the eye must be the world eye too.
			view.eye = { eye.x, eye.y, eye.z };
			// Jittered, like the engine's first-person draws. On the first frame the previous camera is the current one.
			const Draws::PreviousCamera current{ view.viewProj, eye };
			f.perFrame.fill(std::byte{ 0 });
			Draws::PerFrameBlock(view, Draws::FrameBlockNow(), true, f.havePrevious ? &f.previous : &current, f.perFrame.data());
			f.viewProj = view.viewProj;
			f.eye = eye;
			f.previous = current;
			f.havePrevious = true;
			return true;
		}
	}

	void TakeDepthRange(bool a_controlDriven)
	{
		// The depth range is a revision input. Setting it here keeps the change outside any epoch's execution.
		auto& draws = IndirectDraws::Get();
		if (draws.ViewState(gView))
			draws.SetViewDepthRange(gView, *REL::Relocation<float*>{ REL::Offset(a_controlDriven ? kFarDepthRangeControlDriven : kFarDepthRange) });
	}

	bool DrawnCamera(std::array<float, 16>& a_viewProj, RE::NiPoint3& a_eye, float& a_depthRange)
	{
		const auto& f = FrameState();
		if (f.depthFrame != Scene::FrameView::Get().SceneStep())
			return false;
		// ViewProj of VS_PerFrame.
		std::memcpy(a_viewProj.data(), f.perFrame.data() + 8 * 16, sizeof(a_viewProj));
		a_eye = f.eye;
		a_depthRange = IndirectDraws::Get().ViewDepthRange(gView);
		return true;
	}

	void ExecuteDepth(const Api::ViewPointContext&)
	{
		DCLF_ZONE("CS.DCLF.ExecuteFirstPersonDepth");
		auto& draws = IndirectDraws::Get();
		if (!draws.ViewState(gView))
			return;
		auto& f = FrameState();
		const std::uint32_t frameNumber = Scene::FrameView::Get().SceneStep();
		auto skip = [&](std::uint32_t a_cause) { ++f.skipped[a_cause]; };
		if (!Extensions::ViewRegistered(gView) || !f.latch || f.latchFrame != frameNumber)
			return skip(0);
		const auto set = Scene::FrameView::Get().FrameClaims();
		if (!set || !(set->drawn & kSetFirstPerson))
			return skip(0);
		if (!draws.ViewCovered(gView))
			return skip(1);
		// Main::Draw sets the camera up before RenderDepth, so it is already this frame's here.
		if (!CaptureCamera(f))
			return skip(2);
		// The passes are committed into the main depth commit. If that did not commit, nothing is drawn.
		IndirectDraws::ViewListed listed;
		switch (draws.TakeViewInputs(gView, IndirectDraws::ViewInputsFrom::DepthThisFrame, listed)) {
		case IndirectDraws::ViewInputsTaken::Stale:
			return skip(3);
		case IndirectDraws::ViewInputsTaken::NoTarget:
			return skip(4);
		case IndirectDraws::ViewInputsTaken::Taken:
			break;
		}
		const std::array<Draws::ViewFace, 1> faces{ Draws::ViewFace{ true, std::span<const std::byte>(f.perFrame.data(), f.perFrame.size()), f.viewProj, f.eye } };
		switch (draws.SubmitViewEpoch(gView, 0, listed, faces)) {
		case ViewSubmit::NoRevision:
			return skip(1);
		case ViewSubmit::NoOwners:
			return skip(4);
		case ViewSubmit::Failed:
			logger::error("[DCLF] the first-person depth epoch's commit failed");
			return skip(5);
		case ViewSubmit::Submitted:
			break;
		}
		++f.depthEpochs;
		f.depthFrame = frameNumber;
	}

	void ExecuteColour()
	{
		DCLF_ZONE("CS.DCLF.ExecuteFirstPersonColour");
		auto& draws = IndirectDraws::Get();
		if (!draws.ViewState(gView))
			return;
		auto& f = FrameState();
		const std::uint32_t frameNumber = Scene::FrameView::Get().SceneStep();
		auto skip = [&](std::uint32_t a_cause) { ++f.skipped[a_cause]; };
		if (!Extensions::ViewRegistered(gView) || !f.latch || f.latchFrame != frameNumber || !draws.ViewCovered(gView))
			return;
		// The colour epoch draws what this frame's depth epoch culled.
		if (f.depthFrame != frameNumber)
			return skip(6);
		IndirectDraws::ViewListed listed;
		if (draws.TakeViewInputs(gView, IndirectDraws::ViewInputsFrom::ColourThisFrame, listed) != IndirectDraws::ViewInputsTaken::Taken)
			return skip(3);
		switch (draws.SubmitViewEpoch(gView, 1, listed, {})) {
		case ViewSubmit::NoRevision:
			return skip(1);
		case ViewSubmit::NoOwners:
			return skip(4);
		case ViewSubmit::Failed:
			logger::error("[DCLF] the first-person colour epoch failed");
			return skip(5);
		case ViewSubmit::Submitted:
			break;
		}
		++f.colourEpochs;
	}

	std::string Report()
	{
		auto& draws = IndirectDraws::Get();
		const auto* state = draws.ViewState(gView);
		if (!state)
			return {};
		auto& f = FrameState();
		const bool on = Extensions::ViewRegistered(gView);
		if (!f.frames && !on)
			return {};
		const auto& s = f.skipped;
		std::string text = fmt::format("[DCLF] first person (T7e): {} frames, {} with first person latched; epochs: {} depth (in the Z-prepass epoch), {} colour; not drawn: "
									   "{} not the view's frame, {} not covered, {} without the camera, {} stale inputs, {} without resources, {} failed{}, {} colour without the "
									   "frame's depth epoch{}; targets colour {} motion {} depth {}, {} first-person pipeline slots, {} pipelines ready, depth range {:.4f}\n",
			f.frames, f.latched, f.depthEpochs, f.colourEpochs, s[0], s[1], s[2], s[3], s[4], s[5], s[5] ? " <- EPOCH FAILED" : "", s[6],
			s[6] ? " <- NO DEPTH EPOCH" : "", static_cast<int>(state->targets.colour), static_cast<int>(state->targets.colour2), static_cast<int>(state->targets.depth), f.slots,
			f.pipelinesReady, draws.ViewDepthRange(gView));
		const auto particles = FrameValues::TakeFirstPersonPaletteStats();
		text += fmt::format("[DCLF] first person's forward part (T7e): {:.1f} forward members a frame (blended Lighting, effects, particles; the main set's pipelines "
							"through their state classes' colour signatures, sorted back to front); particle members: {} expansions of {} particles faced to the first-person eye, "
							"their snapshots' bound at most {:.0f} units from it{}{}\n",
			f.frames ? static_cast<double>(f.forwardMembers) / static_cast<double>(f.frames) : 0.0, particles.writes, particles.units, particles.farthest,
			particles.farthest > 2000.0f ? " <- FIRST-PERSON PARTICLE SPACE" : "",
			state->forwardCompatible.load(std::memory_order_acquire) ? "" : "; the main depth format is not kPOST_ZPREPASS_COPY's: forward members are not drawn");
		const std::uint32_t depthFrame = f.depthFrame;
		f.frames = f.latched = f.depthEpochs = f.colourEpochs = f.forwardMembers = 0;
		f.skipped = {};
		f.depthFrame = depthFrame;
		return text;
	}
}
