#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodMirror.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodTables.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Render/IndirectDraws.h"

#include <string>

namespace DCLF::Features::TreeLod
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
			a_text += fmt::format(
				"[DCLF] tree LOD draws: {}{} depth commits, {} shape slots sent; tables {} shape and {} mesh slots\n",
				IndirectDraws::Get().DrawFamilyOwned(Api::DrawFamily::TreeInstances) ? "" : "off, ", tables->uploads, tables->slotsSent,
				Draws::NamedUnits(adopted, tables->shapes), Draws::NamedUnits(adopted, tables->meshes));
			tables->uploads = tables->slotsSent = 0;
		}

		void MirrorText(std::string& a_text)
		{
			auto& mirror = RenderMirror();
			const auto s = mirror.TakeStats();
			a_text += fmt::format("[DCLF] tree LOD mirror: {} shapes, {} instances; {} adds, {} changes, {} removes\n",
				mirror.Size(), mirror.InstanceCount(), s.adds, s.changes, s.removes);
		}
	}

	void RegisterReport(Api::InstallContext& a_context)
	{
		a_context.RegisterReportLines({ .name = "tree-lod draws", .text = &DrawsText });
		a_context.RegisterReportLines({ .name = "tree-lod mirror", .text = &MirrorText });
	}
}
