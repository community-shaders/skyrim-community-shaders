#include "Features/DrawcallLimitFix/Features/Shadows/Local/LightViews.h"

#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Sun/SunViews.h"
#include "Snapshot/ShadowCameras.h"

namespace DCLF::Features::Shadows::Local
{
	void PlaceViews(RE::BSShadowLight& a_light, Native::ShadowLight& a_out)
	{
		auto& data = a_light.GetRuntimeData();
		for (auto& view : a_out.views) {
			if (a_out.kind == Native::LightKind::Directional && !view.focus) {
				if (const auto& sun = Sun::SunBoard(); sun.valid && view.descriptor < sun.count)
					view.camera = sun.cascades[view.descriptor];
				continue;
			}
			const auto& descriptor = view.focus ? data.focusShadowmapDescriptors[view.descriptor] : data.shadowmapDescriptors[view.descriptor];
			const auto* camera = descriptor.camera.get();
			if (!camera)
				continue;
			auto& to = view.camera;
			ShadowCameras::CameraMatrices(*camera, to);
			ShadowCameras::FrustumPlanes(const_cast<RE::NiCamera*>(camera)->GetRuntimeData2().viewFrustum, camera->world, to.frustum);
			to.valid = true;
			// No caster volume: the engine's focus accumulation (AE 107603) culls nothing.
			if (view.focus)
				continue;
			// The caster volume UpdateCamera left on the light's culling process, and what its cull tests.
			const auto* process = static_cast<const RE::NiCullingProcess*>(descriptor.cullingProcess);
			if (process && process->doCustomCullPlanes)
				ShadowCameras::CullPlanes(process, *camera, to.caster);
			// A point light's process (BSParabolicCullingProcess) culls without planes, and with none nothing is outside.
			const bool parabolic = a_out.kind == Native::LightKind::Parabolic;
			if (!parabolic || (process && process->doCustomCullPlanes))
				ShadowCameras::CullPlanes(process, *camera, to.cull);
			to.portalContext = a_out.portalContext;
			// A point light's cull (AE 108602) tests descriptor 0's camera and the light's radius for every view.
			if (const auto* first = parabolic ? data.shadowmapDescriptors[0].camera.get() : nullptr) {
				const auto& r = first->world.rotate.entry;
				const auto& t = first->world.translate;
				to.parabolic = true;
				to.parabolicBack = view.descriptor == 1;
				to.parabolicBothSides = a_light.shadowMapCount == 2;
				to.parabolicSphere = { t.x, t.y, t.z, a_out.hasNiLight ? a_out.radius : 0.0f };
				to.parabolicPlane = { r[0][0], r[1][0], r[2][0], (t.y * r[1][0] + r[0][0] * t.x) + t.z * r[2][0] };
			}
		}
	}
}
