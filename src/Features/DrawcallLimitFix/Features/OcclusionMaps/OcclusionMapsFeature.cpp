#include "Features/DrawcallLimitFix/Features/OcclusionMaps/OcclusionMaps.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/Skylighting.h"
#include "Features/Skylighting/SkylightingPasses.h"
#include "RenderGraph/GraphResources.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

namespace DCLF::Features::OcclusionMaps
{
	namespace
	{
		void ImportSkyTarget(Api::OcclusionTargetImport& a_import)
		{
			if (const auto* map = SkylightingPasses::Get().OcclusionMap()) {
				a_import.supplied = true;
				a_import.texture = map->D3D11();
				a_import.view = map->DSV();
				a_import.graph = map->Graph();
			}
		}

		/**
		 * @brief Skylighting's probe grid floor, latched before this frame's grid update: the lower of the last update's bottom and this frame's, so
		 * a camera that moved down draws no fewer occluders. -FLT_MAX after a reset.
		 */
		float SkyFloorHeight()
		{
			const auto& skylighting = globals::features::skylighting;
			float bottom = skylighting.probeGridBottomZ;
			if (bottom > -FLT_MAX) {
				// The render frame's camera: the adopted snapshot's, turned by late look.
				if (const auto& view = Snapshot::FrameCamera::View(); Snapshot::Current() && view.valid)
					bottom = std::min(bottom, skylighting.ProbeGridBottomZ(view.position.z));
			}
			return bottom - Skylighting::OCCLUSION_BELOW_GRID_MARGIN;
		}

		void Install(Api::InstallContext& a_context)
		{
			// Skylighting loads, or fails to, before the features install.
			const bool skylighting = globals::features::skylighting.loaded;
			if (skylighting)
				a_context.RegisterOcclusionMap({ .map = Api::OcclusionMap::Sky,
					.name = "DCLF Skylighting occlusion map",
					.technique = &SkylightingTechnique,
					.minRadius = true,
					.floorHeight = &SkyFloorHeight,
					.importTarget = &ImportSkyTarget,
					.camera = &SkyCamera });
			a_context.RegisterOcclusionMap({ .map = Api::OcclusionMap::Precipitation,
				.name = "DCLF precipitation occlusion mask",
				.technique = skylighting ? &PrecipitationTechnique : &EnginePrecipitationTechnique,
				.minRadius = skylighting,
				.camera = &PrecipitationCamera });
		}
	}

	Api::Feature Feature() { return { "occlusion maps", &Install }; }
}
