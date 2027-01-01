// The draw families a trees view draws per face, such as tree LOD. Render thread.

#include "SceneRenderer/Render/Internal.h"

#include "SceneRenderer/Settings/Toggles.h"

namespace SceneRenderer
{
	void IndirectDraws::ResolveViewFaces(Api::ViewSetId a_view, bool a_on, const PipelineCatalog* a_catalog)
	{
		if (!TraitsOf(a_view).trees)
			return;
		auto& state = impl->View(a_view);
		std::vector<ForwardPipelineKey> used;
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
			const auto family = static_cast<Api::DrawFamily>(d);
			auto& faces = state.faces[d];
			faces.pipeline = {};
			bool building = false, failed = false;
			// Grass has no faces and so no forward pipeline.
			if (a_on && Extensions::DrawFamilyHasFaces(family)) {
				const ForwardPipelineKey key{ 0, 0, DrawFamilyLaneSlotOf(family).forwardFlags };
				used.push_back(key);
				faces.pipeline = ForwardPipelineOf(a_catalog, key, state.targets);
				const auto* entry = a_catalog ? a_catalog->FindForward(key) : nullptr;
				failed = entry && entry->failed;
				const bool toCome = !faces.pipeline.valid() && !failed;
				building = toCome && (impl->FamilyState(d) & Impl::kFamilyExpected);
			}
			faces.building.store(building, std::memory_order_release);
			faces.failed.store(failed, std::memory_order_release);
			faces.ready = faces.pipeline.valid();
		}
		if (used != state.faceKeys) {
			state.faceKeys = used;
			DrawPipelines::Get().PostUsedForwardKeys(a_view, true, std::move(used));
		}
	}

	void IndirectDraws::DecideViewFaces(Api::ViewSetId a_view)
	{
		if (!TraitsOf(a_view).trees)
			return;
		// Only while DCLF owns the main view's family and the faces' row is ready to draw.
		auto& state = impl->View(a_view);
		const auto* scene = impl->scene.get();
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
			const auto family = static_cast<Api::DrawFamily>(d);
			const auto& faces = Extensions::DrawFamilyOf(family).faces;
			auto& own = state.faces[d];
			const auto rowDraws = [&] {
				own.row.assign(faces.rowBytes, std::byte{});
				Api::DrawFamilyFaceRow query{ *scene, true, own.row, nullptr };
				return faces.row && faces.row(query);
			};
			state.facesOwned[d] = ViewDrawable(a_view) && state.covered && own.ready && (impl->FamilyState(d) & Impl::kFamilyOwned) && scene && rowDraws();
		}
	}

	void IndirectDraws::SetViewRootsShown(Api::ViewSetId a_view, std::uint32_t a_roots)
	{
		impl->View(a_view).rootsShown = a_roots;
	}

	void IndirectDraws::SetViewTechniquesLeftOut(Api::ViewSetId a_view, std::uint64_t a_techniques)
	{
		if (impl->View(a_view).techniquesLeftOut.exchange(a_techniques, std::memory_order_relaxed) != a_techniques)
			impl->PostRevisionInputs();
	}

	ViewFamilyRows IndirectDraws::Impl::ViewFaceRows(ViewKind a_kind, const ViewFrame& a_shape, std::vector<std::shared_ptr<const void>>& a_owners)
	{
		// Zero without the scene, the shape's pipeline or the family.
		ViewFamilyRows rows{};
		auto& state = View(a_kind);
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
			const auto family = static_cast<Api::DrawFamily>(d);
			if (!Extensions::DrawFamilyHasFaces(family))
				continue;
			const auto& faces = Extensions::DrawFamilyOf(family).faces;
			auto& own = state.faces[d];
			own.row.assign(faces.rowBytes, std::byte{});
			const bool shown = faces.root >= Api::ViewRoot::Count || (state.rootsShown & Api::ViewRootBit(faces.root));
			if (scene && faces.row) {
				Api::DrawFamilyFaceRow row{ *scene, shown && a_shape.faces[d].pipeline.valid() && own.pipeline.valid() && state.facesOwned[d], own.row, &a_owners };
				faces.row(row);
			}
			rows[d] = own.row;
		}
		return rows;
	}
}
