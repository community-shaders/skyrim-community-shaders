// The frame's faces, committed inside the depth commit, which hosts their passes.

#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionView.h"
#include "Utils/Zones.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

namespace DCLF::Features::Reflection
{
	void Execute(const Api::ViewPointContext&)
	{
		DCLF_ZONE("CS.DCLF.ExecuteReflection");
		auto& draws = IndirectDraws::Get();
		if (!draws.ViewState(gView))
			return;
		auto& reflection = FrameState();
		// Taken whatever happens, so the next frame captures its own.
		auto faces = reflection.faces;
		for (auto& face : reflection.faces)
			face.captured = false;
		const auto skip = [&](const char* a_why) {
			++reflection.report.lodLeft;
			reflection.report.lodLeftWhy = a_why;
		};
		const auto set = Scene::FrameView::Get().FrameClaims();
		if (!set || !(set->drawn & kSetReflection))
			return skip("the reflection is not the set's");
		if (std::none_of(faces.begin(), faces.end(), [](const auto& a_face) { return a_face.captured; }))
			return;
		// The faces draw from the frame's whole publication and their own frame constants.
		IndirectDraws::ViewListed listed;
		DCLF_ZONE_NAMED(reflectionSetup, "CS.DCLF.Reflection.Setup", true);
		if (draws.TakeViewInputs(gView, IndirectDraws::ViewInputsFrom::DepthThisFrameTargetAfter, listed) != IndirectDraws::ViewInputsTaken::Taken)
			return skip("stale inputs");
		if (!FrameIndirectStateValid() || !draws.SetUpView(gView) || !draws.ImportViewTarget(gView, reflection.cube.get()))
			return skip("no resources");
		// The faces have no LOD this frame.
		if (!draws.ViewCovered(gView))
			return skip("not covered");
		std::array<Draws::ViewFace, kFaces> views{};
		for (std::uint32_t f = 0; f < kFaces; ++f)
			if (faces[f].captured)
				views[f] = { true, std::span(faces[f].perFrame.data(), faces[f].perFrameBytes), faces[f].viewProj, faces[f].eye };
		DCLF_ZONE_NAMED(reflectionSubmit, "CS.DCLF.Reflection.Submit", true);
		switch (draws.SubmitViewEpoch(gView, 0, listed, views)) {
		case IndirectDraws::ViewSubmit::NoRevision:
			return skip("not covered");
		case IndirectDraws::ViewSubmit::NoOwners:
			return skip("no resources");
		case IndirectDraws::ViewSubmit::Failed:
			logger::error("[DCLF] the reflection faces' epoch failed");
			++reflection.report.epochsFailed;
			return;
		case IndirectDraws::ViewSubmit::Submitted:
			return;
		}
	}

	std::string Report()
	{
		if (!IndirectDraws::Get().ViewState(gView))
			return {};
		const auto s = std::exchange(FrameState().report, {});
		const auto last = [](const std::string& a_why) { return a_why.empty() ? std::string() : fmt::format(" (last: {})", a_why); };
		return fmt::format("[DCLF] reflection faces: {} drawn, {} not drawn{}; LOD left out of {} frames{}, {} epochs failed{}\n", s.drawn, s.left,
			last(s.leftWhy), s.lodLeft, last(s.lodLeftWhy), s.epochsFailed, s.epochsFailed ? " <- EPOCH FAILED" : "");
	}
}
