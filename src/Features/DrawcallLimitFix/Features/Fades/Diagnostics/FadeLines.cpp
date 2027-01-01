#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <algorithm>
#include <string>

namespace DCLF::Features::Fades
{
	namespace
	{
		void RootsText(std::string& a_text)
		{
			const auto& lodTables = Scene::FrameView::Get().GetTables();
			const auto lodSkins = std::ranges::count_if(lodTables.drawnRanges, [](std::uint32_t a_ranges) { return (a_ranges & (kRangeChain | kRangeLod)) == kRangeLod; });
			const auto* listed = Extensions::RootListOf(lodTables).index;
			a_text += fmt::format("[DCLF] fade roots: {} listed; {} LOD skins (drawn at their root's level on the GPU)\n", listed ? listed->size() : 0u, lodSkins);
		}

		void WriteBackText(std::string& a_text)
		{
			const auto* scene = IndirectDraws::Get().Scene();
			if (const auto* fades = scene ? SceneOf(*scene) : nullptr; fades && fades->fadeWriteBack) {
				// A lost event leaves its node mid-fade until the root is listed again.
				if (const auto list = fades->fadeWriteBack->list->Stats(true); list.overflowed || list.missed)
					a_text += fmt::format("[DCLF] fade write-back: {} events past their list of {}, {} arms missed\n", list.overflowed, list.largest, list.missed);
			}
		}
	}

	void RegisterDiagnostics(Api::InstallContext& a_context)
	{
		a_context.RegisterReportLines({ .name = "fade roots", .always = true, .text = &RootsText });
		a_context.RegisterReportLines({ .name = "fade write-back", .text = &WriteBackText });
	}
}
