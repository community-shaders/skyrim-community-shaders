// FocusViews: the focus views' board, the Focus source's camera over it, and the engine's focus targets.

#include "Features/DrawcallLimitFix/Features/Shadows/Local/FocusViews.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "Snapshot/ShadowCameras.h"

#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"

#include "State.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Shadows::Local
{
	std::uint32_t EngineFocusTargetCount()
	{
		return SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount);
	}

	const RE::NiAVObject* EngineFocusTarget(std::uint32_t a_index)
	{
		const auto* targets = SceneRenderer::Engine::Global<const std::byte*>(SceneRenderer::Engine::Address::kFocusTargets);
		if (!targets || a_index >= EngineFocusTargetCount())
			return nullptr;
		return SceneRenderer::Engine::At<const RE::NiAVObject*>(targets, std::size_t(a_index) * 16 + 8);
	}

	FocusFrame& FocusBoard()
	{
		static FocusFrame frame;
		return frame;
	}

	void FocusCamera(Api::ShadowSourceCamera& a_camera)
	{
		// Native's render side reads the copy its light set carries.
		const auto* boards = Native::AdoptedBoards();
		const auto& board = boards && boards->focus ? *boards->focus : FocusBoard();
		const std::uint32_t frame = boards && boards->focus ? board.sceneFrame : a_camera.sceneFrame;
		a_camera.camera = board.CascadeOf(a_camera.light, a_camera.descriptor, frame);
		a_camera.focusTarget = board.TargetOf(a_camera.descriptor, frame);
	}

	void FocusTargets(Api::ShadowFocusTargets& a_targets)
	{
		const auto* boards = Native::AdoptedBoards();
		const bool adopted = boards && boards->focus;
		const auto& board = adopted ? *boards->focus : FocusBoard();
		if (!adopted && board.sceneFrame != a_targets.sceneFrame)
			return;
		a_targets.count = (std::min)(board.targetCount, Api::ShadowFocusTargets::kMax);
		for (std::uint32_t i = 0; i < a_targets.count; ++i)
			a_targets.targets[i] = board.targets[i];
	}

	FocusViews& FocusViews::Get()
	{
		static FocusViews instance;
		return instance;
	}

	void FocusViews::Update(const RE::BSShadowLight* a_light)
	{
		auto& board = FocusBoard();
		auto& hosts = board.hosts;
		const std::uint32_t frame = Scene::FrameView::Get().SceneStep();
		if (frame != board.sceneFrame) {
			hosts.clear();
			board.sceneFrame = frame;
		}
		// The targets the cameras were aimed at.
		constexpr std::uint32_t kMaxFocus = FocusFrame::kMaxFocus;
		const std::uint32_t targetCount = board.targetCount = std::min(EngineFocusTargetCount(), kMaxFocus);
		for (std::uint32_t i = 0; i < kMaxFocus; ++i)
			board.targets[i] = i < targetCount ? EngineFocusTarget(i) : nullptr;
		FocusFrame::Host* host = nullptr;
		for (auto& existing : hosts)
			if (existing.light == a_light)
				host = &existing;
		if (!host) {
			host = &hosts.emplace_back();
			host->light = a_light;
		}
		auto& data = const_cast<RE::BSShadowLight*>(a_light)->GetRuntimeData();
		host->views.assign(targetCount, ShadowCameras::Camera{});
		for (std::uint32_t d = 0; d < targetCount; ++d) {
			const auto* camera = data.focusShadowmapDescriptors[d].camera.get();
			if (!camera)
				continue;
			auto& view = host->views[d];
			ShadowCameras::CameraMatrices(*camera, view);
			ShadowCameras::FrustumPlanes(const_cast<RE::NiCamera*>(camera)->GetRuntimeData2().viewFrustum, camera->world, view.frustum);
			// No caster volume and no cull: the focus accumulation registers the target's subtree whole.
			view.valid = true;
		}
	}
}
