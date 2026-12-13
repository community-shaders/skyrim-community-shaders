#include "Features/DrawcallLimitFix/Core/Render/CameraCuts.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Snapshot/FrameCamera.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <array>

namespace DCLF::CameraCuts
{
	namespace
	{
		// The main camera, in the world scene graph at +0x128.
		constexpr std::size_t kSceneGraphCamera = 0x128;
		// A camera cut is a move past any locomotion (a sprinting horse is about 20 units a frame at 60 fps) or a turn past 30 degrees.
		constexpr float kCutDistance = 256.0f;
		constexpr float kCutTurnCosine = 0.8660254f;

		/** @brief The last camera of one thread's frames, as its eye and rotation rows. */
		struct LastCamera
		{
			std::array<float, 12> camera{};
			bool known = false;

			/** @brief Takes the camera and returns whether it moved past kCutDistance or turned past kCutTurnCosine. */
			bool Take(const RE::NiPoint3& a_eye, const RE::NiMatrix3& a_rotation)
			{
				const auto& r = a_rotation.entry;
				const std::array<float, 12> now{ a_eye.x, a_eye.y, a_eye.z, r[0][0], r[0][1], r[0][2], r[1][0], r[1][1], r[1][2], r[2][0], r[2][1], r[2][2] };
				const auto last = std::exchange(camera, now);
				if (!std::exchange(known, true))
					return false;
				const float dx = now[0] - last[0], dy = now[1] - last[1], dz = now[2] - last[2];
				float trace = 0.0f;
				for (std::uint32_t i = 3; i < 12; ++i)
					trace += now[i] * last[i];
				const float cosine = std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f);
				return dx * dx + dy * dy + dz * dz > kCutDistance * kCutDistance || cosine < kCutTurnCosine;
			}
		};
		LastCamera updated;  // the game half's
		LastCamera drawn;    // the render half's

		void NoteCut() { IndirectDraws::Get().NoteCameraCut(Scene::FrameView::Get().SceneStep()); }
	}

	void NoteUpdate()
	{
		const auto* sceneGraph = Engine::Global<const std::byte*>(Engine::Address::kWorldSceneGraph);
		const auto* camera = sceneGraph ? Engine::At<const RE::NiCamera*>(sceneGraph, kSceneGraphCamera) : nullptr;
		if (camera && updated.Take(camera->world.translate, camera->world.rotate))
			NoteCut();
	}

	void NoteDrawn()
	{
		const auto& camera = ::Snapshot::FrameCamera::View();
		if (!camera.valid) {
			drawn.known = false;
			return;
		}
		const bool cut = drawn.Take(camera.position, camera.rotation);
		if (cut)
			NoteCut();
		static const bool stats = ::Switches::On("CS_DCLF_STATS");
		if (!stats)
			return;
		static std::uint32_t renders = 0, cuts = 0;
		cuts += cut ? 1u : 0u;
		if (++renders < 600)
			return;
		logger::info("[DCLF] drawn camera cuts: {} in {} renders", cuts, renders);
		renders = cuts = 0;
	}
}
