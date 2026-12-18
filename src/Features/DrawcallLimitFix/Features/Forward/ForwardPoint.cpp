// The main pass's blended draw point, where the forward epoch runs.
// The blended draw is also where CS's deferred+water stage (and the water and post-water stages that DCLF's water epochs split
// off it) commits, every world frame, even when the forward epoch does not run.

#include "Features/DrawcallLimitFix/Features/Forward/Forward.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/Triggers.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "Globals.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>
#include <utility>

namespace DCLF::Features::Forward
{
	namespace
	{
		namespace Address
		{
			inline constexpr Engine::Offset kRefractionNormalsBegun{ { 415291 }, { 528345 } };  // Byte. Set once the normals are cleared this frame.
			inline constexpr Engine::Offset kRefractionNormalsDrawn{ { 415292 }, { 528346 } };  // Byte. ISRefraction's IsActive reads it.
		}

		Api::TriggerId blendedDraw;

		// Set the flags FUN_1414b4860 sets, so ISRefraction runs. The engine clears both flags when it renders.
		void MarkRefractionNormals()
		{
			static REL::Relocation<std::uint8_t*> normalsBegun{ REL::Offset(Address::kRefractionNormalsBegun) };
			static REL::Relocation<std::uint8_t*> normalsDrawn{ REL::Offset(Address::kRefractionNormalsDrawn) };
			*normalsBegun = 1;
			*normalsDrawn = 1;
		}
	}

	void NativeBlendedDraw(bool a_afterWater)
	{
		// Under water, the water comes after this point, so the sun stage's water steps draw it.
		if (!a_afterWater) {
			static bool logged = false;
			if (!std::exchange(logged, true))
				logger::info("[DCLF] forward: the main pass's blended draw came before the water (the camera is under water)");
		}
		// The stages before the blended draw end here, in frame order: DCLF's water epochs may have split deferred+water.
		for (const auto stage : { ::RenderGraph::Frame::SegmentId::Deferred, ::RenderGraph::Frame::SegmentId::Water, ::RenderGraph::Frame::SegmentId::PostWater })
			(void)FrameAnchors::TapPoint(stage);
		Extensions::TriggerScope trigger(blendedDraw);
		if (SubmitForwardEpoch())
			MarkRefractionNormals();
	}

	void BindTrigger(Api::InstallContext& a_context)
	{
		blendedDraw = a_context.FindTrigger("blended.draw");
	}
}
