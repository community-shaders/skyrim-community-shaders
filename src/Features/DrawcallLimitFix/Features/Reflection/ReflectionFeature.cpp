#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionView.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

#include <string>

namespace DCLF::Features::Reflection
{
	namespace
	{
		void Lines(std::string& a_text)
		{
			a_text += Report();
		}

		/** @brief Only slots of a LOD Lighting technique, with their own descriptors. */
		bool LodPipelines(const Api::ProgramKey& a_key, Api::ViewSetPipeline&)
		{
			return SceneRenderer::LodLightingTechnique(a_key.passDescriptor);
		}

		/** @brief The main set's LOD techniques and tree LOD on the engine's cube, with DCLF's own depth. */
		Api::ViewContribution Contribution()
		{
			return { .phase = kSetReflection,
				.membership = Api::ViewMembership::LodTechniques,
				.shape = { .faces = kFaces,
					.trees = true,
					.viewBits = kViewReflection,
					.name = "reflection",
					.prefix = "cs.dclf.reflection",
					.blocks = "face-blocks",
					.target = "cube",
					.targets = Api::ViewTargets::EngineColour },
				.covered = &Covered,
				.cpuPipeline = true,
				.pipelines = &LodPipelines };
		}

		void Install(Api::InstallContext& a_context)
		{
			// The sky family draws the faces' sky.
			gView = a_context.RegisterView(Contribution());
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::FrameStartAfterTreeLod, .run = &Prepare });
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::DepthCommitted, .run = &Execute });
			// The engine's update hides these.
			a_context.RegisterCullHiddenSource({ .bit = Api::CullHiddenBit::AsNow, .nodes = &CullHiddenByUpdate });
			a_context.RegisterReportLines({ .name = "reflection", .text = &Lines });
		}
	}

	Api::Feature Feature()
	{
		return { .name = "reflection", .install = &Install, .earlyHooks = &ReflectionFaces::Install, .preflight = &ReflectionFaces::Preflight };
	}
}
