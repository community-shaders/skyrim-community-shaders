// Which engine roots a covered view's faces draw. Render thread.
// See dclf-architecture.md, "Water reflections".

#include "Features/DrawcallLimitFix/Core/Render/Internal.h"

#include "Features/DrawcallLimitFix/Core/Extensions/DrawFamilies.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Views.h"
#include "Features/DrawcallLimitFix/Core/Settings/Toggles.h"

namespace DCLF
{
	std::uint32_t IndirectDraws::ViewLodRootsOwned(Api::EngineView a_view)
	{
		// A root is owned when DCLF's faces draw its family, when that family has nothing to draw, or when its contribution's
		// rootOwned says so.
		if (!ViewDrawable(a_view) || !impl->ViewCovered(a_view))
			return 0;
		std::uint32_t owned = 0;
		const auto& facesOwned = impl->View(a_view).facesOwned;
		for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f) {
			const auto root = Extensions::DrawFamilies()[f].contribution.faces.root;
			owned |= ((facesOwned[f] || impl->familyEmpty[f]) && root < Api::ViewRoot::Count) ? Api::ViewRootBit(root) : 0u;
		}
		const auto& views = Extensions::Views();
		const Api::ViewRootFrame frame{ a_view };
		for (std::size_t r = 0; r < Extensions::kViewRoots; ++r)
			if (const auto rootOwned = views.rootOwned[r]; rootOwned && rootOwned(frame))
				owned |= Api::ViewRootBit(static_cast<Api::ViewRoot>(r));
		return owned;
	}
}
