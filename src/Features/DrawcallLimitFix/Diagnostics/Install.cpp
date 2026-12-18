// Runs the areas' installs once at PostPostLoad, before DCLF's threads start.
#include "Install.h"

#include "Capture/Capture.h"
#include "Features/DrawcallLimitFix/Core/Observe/DrawEvents.h"
#include "Features/DrawcallLimitFix/Core/Observe/Hooks.h"
#include "Features/DrawcallLimitFix/Core/Observe/ReportEvents.h"
#include "Features/DrawcallLimitFix/Core/Observe/SceneEvents.h"
#include "MeshCapture/MeshHistory.h"
#include "MeshCapture/ObjectPicture.h"
#include "PlayerParity.h"
#include "Reports/Draws.h"
#include "Reports/Scene.h"

namespace DCLF::Diagnostics
{
	void InstallReports()
	{
		Subscribe<RenderThreadReport>([](const RenderThreadReport& a_event) { DCLF::Reports::RenderThread(a_event.frame); });
		Subscribe<GateReleasesReport>([](const GateReleasesReport& a_event) { DCLF::Reports::GateReleases(a_event.frame); });
		Subscribe<ScenePassReport>([](const ScenePassReport& a_event) { DCLF::Reports::ScenePassEnd(a_event.store, a_event.sceneFrame); });
		Subscribe<PassStatsReport>([](const PassStatsReport& a_event) { DCLF::Reports::PassStatsLine(a_event.totals, a_event.samples); });
		Subscribe<ColourSunTestReport>([](const ColourSunTestReport& a_event) { DCLF::Reports::ColourSunTestLine(a_event.empty); });
		Subscribe<ScenePoint::SceneLaneWork>([](const On<ScenePoint::SceneLaneWork>&) { DCLF::Capture::RunSceneLaneWork(); });
		Subscribe<EntryRangesChanged>([](const EntryRangesChanged& a_event) { MeshHistory::NoteEntryRanges(a_event.shape, a_event.ranges); });
		Subscribe<IndexPoolUpdated>([](const IndexPoolUpdated& a_event) { MeshHistory::NotePool(a_event.update, a_event.pool); });
		objectPicture = { .wanted = &ObjectPicture::Wanted, .emit = &ObjectPicture::Emit };
	}

	void Install()
	{
		static bool installed = false;
		if (installed)
			return;
		installed = true;
		InstallReports();
		InstallEngine();
		InstallScene();
		InstallDraws();
		PlayerParity::Install();
	}
}
