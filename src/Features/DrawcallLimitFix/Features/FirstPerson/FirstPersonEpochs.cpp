// The depth passes run inside the main depth commit. The colour epoch runs at Main::RenderFirstPersonView's accumulator render. Render thread.

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPersonView.h"
#include "Utils/Zones.h"

#include "EnginePorts/ImageSpace/PostChain.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Native/RenderScene.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/ShadowCameras.h"

namespace DCLF::Features::FirstPerson
{
	namespace
	{
		// f1stPersonFarDepthRange, picked by RenderDepth's second argument.
		constexpr Engine::Offset kFarDepthRange{ { 388994 }, { 512174 } }, kFarDepthRangeControlDriven{ { 388997 }, { 512176 } };

		constexpr std::size_t kDepthRangeOffset = 40 * 16 + 3 * sizeof(float);  // CameraPosAdjust.w in VS_PerFrame

		using ViewSubmit = IndirectDraws::ViewSubmit;

		// VS_PerFrame (b12): the drawn main camera's rotation at the drawn first-person eye, with the first-person camera's frustum and port. That eye
		// trails the world camera by about one update's step while the player runs. FrameValues places the members relative to the same eye.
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
				// FrameValues falls back to the drawn camera's position too.
				RE::NiPoint3 eye = drawn.position;
				Snapshot::FrameCamera::FirstPersonEye(eye);
				eyeWorld = { eye.x, eye.y, eye.z };
			}
			ShadowCameras::CameraMatrices(world, taken.frustum, taken.port, view);
			const RE::NiPoint3 eye{ eyeWorld[0], eyeWorld[1], eyeWorld[2] };
			// The rows were sampled before the first-person shift, so the eye must be the world eye too.
			view.eye = { eye.x, eye.y, eye.z };
			// Jittered, like the engine's first-person draws. After a render without this view the previous camera is the current one.
			const auto render = Scene::FrameView::Get().RenderSerial();
			const Draws::PreviousCamera current{ view.viewProj, eye };
			f.perFrame.fill(std::byte{ 0 });
			Draws::PerFrameBlock(view, Draws::FrameBlockNow(), true, render - f.previousRender <= 1 ? &f.previous : &current, f.perFrame.data());
			// The largest depth of the view's viewport, for the effects' soft fade (Effect.hlsl). The view reads the main view's frame rows, so only its
			// camera block can hold a value of its own.
			const float depthRange = IndirectDraws::Get().ViewDepthRange(gView);
			std::memcpy(f.perFrame.data() + kDepthRangeOffset, &depthRange, sizeof(depthRange));
			f.viewProj = view.viewProj;
			f.eye = eye;
			f.previous = current;
			f.previousRender = render;
			return true;
		}
	}

	void TakeDepthRange(bool a_controlDriven)
	{
		// A revision input, so it is set outside any epoch's execution.
		auto& draws = IndirectDraws::Get();
		if (draws.ViewState(gView))
			draws.SetViewDepthRange(gView, *REL::Relocation<float*>{ REL::Offset(a_controlDriven ? kFarDepthRangeControlDriven : kFarDepthRange) });
	}

	void ExecuteDepth(const Api::ViewPointContext&)
	{
		DCLF_ZONE("CS.DCLF.ExecuteFirstPersonDepth");
		auto& draws = IndirectDraws::Get();
		if (!draws.ViewState(gView))
			return;
		auto& f = FrameState();
		const std::uint32_t frameNumber = Scene::FrameView::Get().SceneStep();
		f.depthMissed = nullptr;
		auto skip = [&](const char* a_cause) { f.depthMissed = a_cause; };
		if (!Extensions::ViewRegistered(gView) || !f.latch || f.latchFrame != frameNumber)
			return;
		const auto set = Scene::FrameView::Get().FrameClaims();
		if (!set || !(set->drawn & kSetFirstPerson))
			return;
		if (!draws.ViewCovered(gView))
			return skip("not covered at the depth");
		// Main::Draw sets the camera up before RenderDepth.
		if (!CaptureCamera(f))
			return skip("no camera");
		IndirectDraws::ViewListed listed;
		switch (draws.TakeViewInputs(gView, IndirectDraws::ViewInputsFrom::DepthThisFrame, listed)) {
		case IndirectDraws::ViewInputsTaken::Stale:
			return skip("stale depth inputs");
		case IndirectDraws::ViewInputsTaken::NoTarget:
			return skip("no depth target");
		case IndirectDraws::ViewInputsTaken::Taken:
			break;
		}
		const std::array<Draws::ViewFace, 1> faces{ Draws::ViewFace{ true, std::span<const std::byte>(f.perFrame.data(), f.perFrame.size()), f.viewProj, f.eye } };
		switch (draws.SubmitViewEpoch(gView, 0, listed, faces)) {
		case ViewSubmit::NoRevision:
			return skip("no depth revision");
		case ViewSubmit::NoOwners:
			return skip("no owners at the depth");
		case ViewSubmit::Failed:
			logger::error("[DCLF] the first-person depth epoch's commit failed");
			return skip("the depth epoch failed");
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
		auto skip = [&](const char* a_cause) {
			++f.missed;
			f.missedCause = a_cause;
		};
		if (!Extensions::ViewRegistered(gView) || !f.latch || f.latchFrame != frameNumber || !draws.ViewCovered(gView))
			return;
		if (f.depthFrame != frameNumber) {
			if (f.depthMissed)
				skip(f.depthMissed);
			return;
		}
		IndirectDraws::ViewListed listed;
		if (draws.TakeViewInputs(gView, IndirectDraws::ViewInputsFrom::ColourThisFrame, listed) != IndirectDraws::ViewInputsTaken::Taken)
			return skip("stale colour inputs");
		switch (draws.SubmitViewEpoch(gView, 1, listed, {})) {
		case ViewSubmit::NoRevision:
			return skip("no colour revision");
		case ViewSubmit::NoOwners:
			return skip("no owners at the colour");
		case ViewSubmit::Failed:
			logger::error("[DCLF] the first-person colour epoch failed");
			return skip("the colour epoch failed");
		case ViewSubmit::Submitted:
			break;
		}
		if (Direct::RefractionBegun())
			::RenderGraph::Engine::PostChain::NoteRefractionDrawn();
		++f.colourEpochs;
	}

	std::string Report()
	{
		auto& f = FrameState();
		if (!f.frames)
			return {};
		std::string text = fmt::format("[DCLF] first person: {} frames shown; {} depth and {} colour epochs", f.frames, f.depthEpochs, f.colourEpochs);
		if (f.missed)
			text += fmt::format("; {} covered frames drew nothing, the last because of: {} <- MISSING", f.missed, f.missedCause);
		text += '\n';
		f.frames = f.depthEpochs = f.colourEpochs = f.missed = 0;
		return text;
	}
}
