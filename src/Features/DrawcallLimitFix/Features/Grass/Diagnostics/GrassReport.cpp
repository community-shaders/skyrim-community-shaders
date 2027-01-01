#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassTables.h"
#include "SceneRenderer/Render/IndirectDraws.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <string>

namespace DCLF::Features::Grass
{
	namespace
	{
		void DrawsText(std::string& a_text)
		{
			const auto* impl = Diagnostics::DrawsView::Find();
			auto* tables = impl && impl->scene ? TablesOf(*impl->scene) : nullptr;
			if (!tables || !tables->uploads)
				return;
			const auto& adopted = impl->Adopted();
			const auto missed = tables->missedCommits;
			a_text += fmt::format(
				"[DCLF] grass draws: {} ({} depth commits, {} shape slots and {} buckets sent; tables {} of {} instance, {} shape and {} mesh "
				"slots; {} buckets waiting for a texture, {} drawing the tables' last changes while they grow; {} commits "
				"that could not draw){}\n",
				IndirectDraws::Get().DrawFamilyOwned(Api::DrawFamily::Grass) ? "drawn" : "not drawn", tables->uploads, tables->shapesSent, tables->bucketsSent,
				tables->sentInstanceSlots, Draws::NamedUnits(adopted, tables->instances), Draws::NamedUnits(adopted, tables->shapes),
				Draws::NamedUnits(adopted, tables->meshes), tables->unboundBuckets, tables->outgrown, missed,
				missed ? " <- GRASS HOLES" : "");
			tables->uploads = tables->shapesSent = tables->bucketsSent = tables->unboundBuckets = tables->outgrown = 0;
		}

		std::string MirrorLine(Mirror& a_mirror)
		{
			const auto s = a_mirror.TakeStats();
			const auto ready = a_mirror.ReadinessOf();
			return fmt::format(
				"[DCLF] grass mirror: {} shapes, {} instances, {} buckets ({} drawable), {} meshes ({} leased, {} failed, {} pending); {} adds, {} shape removes, {} group removes; "
				"index arena {} indices\n",
				a_mirror.Size(), a_mirror.InstanceCount(), a_mirror.BucketCount(), ready.bucketsDrawable, a_mirror.MeshCount(), ready.meshesResolved, ready.meshesFailed,
				ready.meshesPending, s.adds, s.removes, s.groupRemoves,
				a_mirror.IndexArenaEnd());
		}

		void MirrorText(std::string& a_text)
		{
			a_text += MirrorLine(RenderMirror());
		}
	}

	void RegisterReport(Api::InstallContext& a_context)
	{
		a_context.RegisterReportLines({ .name = "grass draws", .text = &DrawsText });
		a_context.RegisterReportLines({ .name = "grass mirror", .text = &MirrorText });
	}
}
