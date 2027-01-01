#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLod.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"

namespace DCLF::Features::TreeLod
{
	namespace
	{
		/**
		 * @brief AmbientColor as BSDistantTreeShader::SetupTechnique (AE 107551) writes it: the ambient colour of the sun's NiLight, which
		 * is the fog's original colour on tree LOD in reflections. DCLF's frame start, game side.
		 */
		void CaptureSunAmbient(float* a_out)
		{
			const auto* state = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
			auto* sceneNode = state ? state->shadowSceneNode[0] : nullptr;
			const auto* sun = sceneNode ? sceneNode->GetRuntimeData().sunLight : nullptr;
			if (!sun || !sun->light)
				return;
			const auto& ambient = sun->light->GetLightRuntimeData().ambient;
			a_out[0] = ambient.red;
			a_out[1] = ambient.green;
			a_out[2] = ambient.blue;
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterFrameConstantRow({ .name = "tree LOD sun ambient", .row = kSunAmbientFrameRow, .capture = &CaptureSunAmbient });
			RegisterTables(a_context);
			RegisterPasses(a_context);
			RegisterFacesCull(a_context);
			RegisterFamily(a_context);
			RegisterReport(a_context);
		}
	}

	Api::Feature Feature()
	{
		// After Core's scene events, before Core's engine side and observers.
		return { .name = "tree-lod", .install = &Install, .earlyHooks = &InstallHooks, .preflight = &PreflightHooks };
	}
}
