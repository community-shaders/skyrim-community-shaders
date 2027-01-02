#include "Install.h"

#include "Draws/Observers.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "MeshCapture/MeshHistory.h"
#include "MeshCapture/ObjectPicture.h"
#include "PlayerParity.h"
#include "Reports/Draws.h"
#include "Reports/Scene.h"
#include "Scene/SceneObservers.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/MirrorEvents.h"
#include "SceneRenderer/Observe/ReleaseGuard.h"
#include "SceneRenderer/Observe/ReportEvents.h"
#include "SceneRenderer/Observe/SceneEvents.h"

namespace DCLF::Diagnostics
{
	void Install()
	{
		// Always, whatever the switches.
		Subscribe<RenderThreadReport>([](const RenderThreadReport& a_event) { Reports::RenderThread(a_event.frame); });
		Subscribe<ScenePassReport>([](const ScenePassReport& a_event) { Reports::ScenePassEnd(a_event.store, a_event.sceneFrame); });
		Subscribe<MirrorCaptureApplied>([](const MirrorCaptureApplied& a_event) { MeshHistory::NoteCapture(a_event.records); });
		Subscribe<MirrorUpdateApplied>([](const MirrorUpdateApplied& a_event) {
			if (a_event.type == SceneRenderer::RecordType::Geometry && a_event.key && (a_event.fields & SceneRenderer::SceneCapture::GeometryRecord::kRenderer))
				MeshHistory::NoteUpdate(a_event.key);
		});
		Subscribe<MirrorDetached>([](const MirrorDetached& a_event) { MeshHistory::NoteDetach(a_event.geometries); });
		Subscribe<MeshSlotWritten>([](const MeshSlotWritten& a_event) { MeshHistory::NoteSlot(a_event); });
		objectPicture = { .wanted = &ObjectPicture::Wanted, .emit = &ObjectPicture::Emit };

		ReleaseGuard::Install();
		InstallMirrorParity();
		InstallDraws();
		PlayerParity::Install();
	}
}
