#pragma once

#include "Snapshot/ShadowCameras.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>
#include <vector>

namespace RE
{
	class BSShadowLight;
	class NiAVObject;
}

namespace SceneRenderer::Api
{
	class ShadowSourceCamera;
	class ShadowFocusTargets;
}

namespace DCLF::Features::Shadows::Local
{
	/**
	 * @brief The focus shadows' views, per focus descriptor below the target count: the camera and target i's node.
	 * The engine's focus accumulation (FUN_1414f0b90) culls nothing, so there is no caster volume. Game half.
	 */
	struct FocusFrame
	{
		static constexpr std::uint32_t kMaxFocus = 4;  // focusShadowmapDescriptors

		struct Host
		{
			const RE::BSShadowLight* light = nullptr;
			std::vector<ShadowCameras::Camera> views;  // by focus descriptor
		};
		std::vector<Host> hosts;  // this frame's
		std::array<const RE::NiAVObject*, kMaxFocus> targets{};
		std::uint32_t targetCount = 0;
		std::uint32_t sceneFrame = ~0u;

		/** @brief a_light's focus view a_descriptor this frame, or null. */
		const ShadowCameras::Camera* CascadeOf(const RE::BSShadowLight* a_light, std::uint32_t a_descriptor, std::uint32_t a_sceneFrame) const
		{
			if (a_sceneFrame != sceneFrame)
				return nullptr;
			for (const auto& host : hosts)
				if (host.light == a_light)
					return a_descriptor < host.views.size() && host.views[a_descriptor].valid ? &host.views[a_descriptor] : nullptr;
			return nullptr;
		}
		/** @brief Focus target a_descriptor's node this frame, or null. */
		const RE::NiAVObject* TargetOf(std::uint32_t a_descriptor, std::uint32_t a_sceneFrame) const
		{
			return a_sceneFrame == sceneFrame && a_descriptor < targetCount ? targets[a_descriptor] : nullptr;
		}
	};

	/** @brief The board. Game half. Its storage is reused in place. */
	FocusFrame& FocusBoard();

	/**
	 * @brief Records the focus views from the cameras Native::UpdateFocusCameras just aimed.
	 * The targets are at 0x14332a488 ({distance, node}) with the count at 0x14332a498. Game half.
	 */
	class FocusViews
	{
	public:
		static FocusViews& Get();
		/** @brief Records a_light's focus views from its focus cameras, after they were aimed. */
		void Update(const RE::BSShadowLight* a_light);

	private:
		FocusViews() = default;
	};

	/** @brief The engine's focus target a_index's node, or null past the count. */
	const RE::NiAVObject* EngineFocusTarget(std::uint32_t a_index);
	std::uint32_t EngineFocusTargetCount();

	/** @brief The Focus source's camera, from the board. */
	void FocusCamera(Api::ShadowSourceCamera& a_camera);
	/**
	 * @brief The Focus source's focusTargets: the board's targets when it holds a_targets' frame. Native takes the copy its light set
	 * carries. Render thread.
	 */
	void FocusTargets(Api::ShadowFocusTargets& a_targets);
}
