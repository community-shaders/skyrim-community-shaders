// The main pass's points, called by Core's FrameDriver: the capture where the opaque batches start, and the colour epoch where they end.

#include "Features/DrawcallLimitFix/Features/MainView/MainView.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include "Features/DrawcallLimitFix/Core/Extensions/Triggers.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelines.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Globals.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/Tripwire/GuestDevice.h"
#include "RenderGraph/Fatal.h"

#include <d3d11.h>

#include <cstdint>
#include <string>

namespace DCLF::Features::MainView
{
	namespace
	{
		Api::TriggerId opaqueAfter;

		/** @brief The main pass's bindings for this frame's colour epoch. Its formats were fixed at setup (DeclaredTargets). */
		bool CaptureMainPass()
		{
			IndirectDraws::Get().CaptureMainPass();
			// Read here because inside the deferred pass the blend table holds the deferred variants.
			DrawPipelines::Get().CaptureEngineStates();
			return true;
		}

		bool BeforeOpaque()
		{
			return CaptureMainPass();
		}

		void AfterOpaque()
		{
			// DCLF's objects must be in the G-buffer and depth before Terrain Blending draws its held terrain. Drawn after it, a buried object
			// would be missing from what the terrain blended onto, and the terrain's depth writes would fail DCLF's EQUAL test.
			auto& draws = IndirectDraws::Get();
			globals::d3d::context->OMSetRenderTargets(0, nullptr, nullptr);  // the epoch writes the G-buffer the context has bound
			Extensions::TriggerScope trigger(opaqueAfter);
			draws.ExecuteColour();  // the colour pass, against the depth written at the first draw
			// DCLF's epoch leaves bindings to the engine's state tracking, so the targets are rebound for the rest of the pass.
			CS_ENGINE_READ(Shaders, RecordTime, globals::game::stateUpdateFlags)->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		}
	}

	void RegisterPrimaryView(Api::InstallContext& a_context)
	{
		opaqueAfter = a_context.FindTrigger("opaque.after");
		a_context.RegisterPrimaryView({ .beforeOpaque = &BeforeOpaque, .afterOpaque = &AfterOpaque });
	}
}
