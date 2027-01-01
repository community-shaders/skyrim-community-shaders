// Which engine roots a covered view's faces draw. Render thread.

#include "SceneRenderer/Render/Internal.h"

#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/Views.h"

namespace SceneRenderer
{
	std::uint32_t IndirectDraws::ViewLodRootsOwned(Api::ViewSetId a_view)
	{
		// Owned when DCLF's faces draw the root's family, the family has nothing to draw, or its contribution's rootOwned says so.
		if (!ViewDrawable(a_view) || !impl->View(a_view).covered)
			return 0;
		std::uint32_t owned = 0;
		const auto& facesOwned = impl->View(a_view).facesOwned;
		for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f) {
			const auto root = Extensions::DrawFamilies()[f].faces.root;
			owned |= ((facesOwned[f] || (impl->FamilyState(f) & Impl::kFamilyEmpty)) && root < Api::ViewRoot::Count) ? Api::ViewRootBit(root) : 0u;
		}
		const auto& views = Extensions::Views();
		const Api::ViewRootFrame frame{ a_view };
		for (std::size_t r = 0; r < Extensions::kViewRoots; ++r)
			if (const auto rootOwned = views.rootOwned[r]; rootOwned && rootOwned(frame))
				owned |= Api::ViewRootBit(static_cast<Api::ViewRoot>(r));
		return owned;
	}

	IndirectDraws::LodRootGaps IndirectDraws::ViewLodRootGaps(Api::ViewSetId a_view) const
	{
		LodRootGaps gaps;
		if (!ViewDrawable(a_view) || !impl->View(a_view).covered)
			return gaps;
		const auto& state = impl->View(a_view);
		for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f) {
			const auto& faces = Extensions::DrawFamilies()[f].faces;
			const auto root = faces.root;
			if (root >= Api::ViewRoot::Count || state.facesOwned[f])
				continue;
			const std::uint8_t decided = impl->FamilyState(f);
			if ((decided & Impl::kFamilyFailed) || state.faces[f].failed)
				gaps.failed |= Api::ViewRootBit(root);
			else if ((decided & (Impl::kFamilyBuilding | Impl::kFamilyWaiting)) || state.faces[f].building || (faces.growing && impl->scene && faces.growing(*impl->scene)))
				gaps.waiting |= Api::ViewRootBit(root);
		}
		return gaps;
	}
}
