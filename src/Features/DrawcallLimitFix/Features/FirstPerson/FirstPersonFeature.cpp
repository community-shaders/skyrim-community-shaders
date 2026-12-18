// FirstPerson feature registration: the view's contribution, hooks and report lines.

#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"

#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <string>

namespace DCLF::Features::FirstPerson
{
	namespace
	{
		void Lines(std::string& a_text)
		{
			a_text += Report();
		}

		/** @brief Forward slots are left to the view's forward part, which draws them with the main set's colour pipelines. */
		bool BucketPipelines(const Api::ViewSetSlot& a_slot, Api::ViewSetPipeline&)
		{
			return !SceneRenderer::RasterForward(a_slot.rasterFlags);
		}

		Api::ViewContribution Contribution()
		{
			return { .forwardDecals = true,
				.phase = kSetFirstPerson,
				.membership = Api::ViewMembership::CategoryRoot,
				.keys = { .keyFlags = kForwardKeyFirstPerson, .cullBackFaces = true },
				.shape = { .faces = 1,
					.forwardPart = true,
					.viewBits = kViewFirstPerson,
					.name = "first-person",
					.prefix = "cs.dclf.first-person",
					.blocks = "block",
					.target = "depth-copy",
					.labels = { "first-person bucket map", "first-person bucket table", "first-person culling latch", "first-person per-frame data",
						"first-person tree rows" },
					.depthRange = 0.1f,
					// The frustum test dropped the weapon at some angles because of its skinned bound.
					// The view holds a handful of objects that are always in front of the camera, so it skips the test.
					// Its depth goes into the main depth, and its colour tests LESS_EQUAL over it.
					.pipeline = { .cull = Api::ViewPipeline::Cull::None, .depth = Api::ViewPipeline::Depth::Main, .colour = Api::ViewPipeline::Colour::Direct } },
				.life = Api::ViewShapeLife::DropWhenNone,
				.area = Api::ViewArea::MainColourViewport,
				.targetImport = Api::ViewTargetImport::DepthTarget,
				.coveredInitially = false,
				.covered = &Covered,
				.captureRoot = &CaptureRoot,
				.cpuPipeline = true,
				.pipelines = &BucketPipelines };
		}

		void Install(Api::InstallContext& a_context)
		{
			gView = a_context.RegisterView(Contribution());
			// The game half reads the engine; the render half's start must run before the coverage, which decides whether the members are drawn.
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::FrameStartGame, .run = &BeginGameFrame });
			RegisterTicketPart(TicketPart::FirstPerson, &TakeTicketPart);
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::FrameStartBeforeCoverage, .run = &BeginFrame });
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::DepthCommitted, .run = &ExecuteDepth });
			a_context.RegisterCullHiddenSource({ .bit = Api::CullHiddenBit::Hidden, .nodes = &CullHiddenSkeleton });
			a_context.RegisterReportLines({ .name = "first person", .point = Api::ReportPoint::AsyncWork, .text = &Lines });
			SubscribeRootViewChecks();
			InstallHooks(a_context);
		}
	}

	Api::Feature Feature()
	{
		return { .name = "first person", .install = &Install, .preflight = &PreflightHooks };
	}
}
