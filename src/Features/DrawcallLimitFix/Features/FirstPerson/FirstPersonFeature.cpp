#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPerson.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Scene/Model/Records.h"

#include <string>

namespace DCLF::Features::FirstPerson
{
	namespace
	{
		void Lines(std::string& a_text)
		{
			a_text += Report();
		}

		/** @brief The view's forward part draws forward slots with the main set's colour pipelines. */
		bool BucketPipelines(const Api::ProgramKey& a_key, Api::ViewSetPipeline&)
		{
			return !SceneRenderer::RasterForward(a_key.rasterFlags);
		}

		Api::ViewContribution Contribution()
		{
			return { .phase = kSetFirstPerson,
				.membership = Api::ViewMembership::CategoryRoot,
				.keys = { .keyFlags = kForwardKeyFirstPerson, .cullBackFaces = true },
				.shape = { .faces = 1,
					.viewBits = kViewFirstPerson,
					.name = "first-person",
					.prefix = "cs.dclf.first-person",
					.blocks = "block",
					.target = "depth-copy",
					.depthRange = 0.1f,
					// The colour tests LESS_EQUAL over the main depth.
					.targets = Api::ViewTargets::MainView },
				.covered = &Covered,
				.captureRoot = &CaptureRoot,
				.cpuPipeline = true,
				.pipelines = &BucketPipelines };
		}

		void Install(Api::InstallContext& a_context)
		{
			gView = a_context.RegisterView(Contribution());
			// The render half's start must run before the coverage, which decides whether the members are drawn.
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::FrameStartGame, .run = &BeginGameFrame });
			RegisterTicketPart(TicketPart::FirstPerson, &TakeTicketPart);
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::FrameStartBeforeCoverage, .run = &BeginFrame });
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::DepthCommitted, .run = &ExecuteDepth });
			a_context.RegisterCullHiddenSource({ .bit = Api::CullHiddenBit::Hidden, .nodes = &CullHiddenSkeleton });
			a_context.RegisterReportLines({ .name = "first person", .text = &Lines });
		}
	}

	Api::Feature Feature()
	{
		return { .name = "first person", .install = &Install };
	}
}
