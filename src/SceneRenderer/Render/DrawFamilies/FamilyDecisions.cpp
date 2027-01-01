// Whether DCLF draws each draw family this frame, decided in the game half and published as the frame's ownership.

#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"
#include "Snapshot/Publication.h"
#include "Utils/Game.h"

#include <algorithm>

namespace SceneRenderer
{
	/** @brief A family's pipelines in this frame's catalog and in the last published render state. */
	struct FamilyBuild
	{
		bool asked = false;     // the lane was asked this frame
		bool program = false;   // the engine has a shader for the family
		bool built = false;     // the catalog has them
		bool recorded = false;  // the adopted revision draws with them
		bool failed = false;    // they cannot be built
		FamilyPipelines pipelines;
	};

	namespace
	{
		/** @brief Asks the lane for a_family's pipelines and says how far they are. */
		FamilyBuild AskFamily(Api::DrawFamily a_family)
		{
			FamilyBuild build;
			build.asked = true;
			const auto f = static_cast<std::size_t>(a_family);
			if (auto* shader = static_cast<RE::BSShader*>(const_cast<void*>(Extensions::DrawFamilyOf(a_family).frame.programSource()))) {
				auto& drawPipelines = DrawPipelines::Get();
				drawPipelines.SetFamilyInputs(a_family, *shader);  // the lane only reads it
				drawPipelines.UseFamily(a_family, true);
				build.program = true;
			}
			const auto* catalog = FrameCatalog();
			build.built = CatalogFamilyPipelines(catalog, a_family, build.pipelines);
			build.failed = catalog && catalog->families[f].failed;
			const auto* render = IndirectDraws::Get().FamilyInputs();
			const auto adopted = render ? render->adopted[f] : nullptr;
			build.recorded = adopted && *adopted == build.pipelines;
			return build;
		}
	}
}

namespace SceneRenderer::Api
{
	bool DrawFamilyFrame::Pipelines(bool a_drawable) const
	{
		*build = AskFamily(family);
		// The family waits until a revision made from a catalog with these pipelines is adopted, so no frame claims it with nothing to draw it.
		const bool owned = build->built && a_drawable && build->recorded;
		if (owned) {
			auto& published = scene->familyPipelines[static_cast<std::size_t>(family)];
			const auto current = published.Load();
			if (!current || *current != build->pipelines) {
				// The handles, with the payload that keeps their pipelines.
				auto held = std::make_shared<const std::pair<FamilyPipelines, std::shared_ptr<const void>>>(
					build->pipelines, FrameCatalog()->families[static_cast<std::size_t>(family)].pipelines);
				const auto* pipelines = &held->first;
				published.Publish(std::shared_ptr<const FamilyPipelines>(std::move(held), pipelines));
			}
		}
		// A failed build's objects are never drawn, so waiting would not help.
		if (waits)
			*waits = a_drawable && !owned && !build->failed;
		return owned;
	}
}

namespace SceneRenderer
{
	void IndirectDraws::PublishFamilyRenderState()
	{
		if (!impl)
			return;
		auto state = std::make_shared<FamilyRenderState>();
		for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
			state->adopted[f] = AdoptedFamilyPipelines(static_cast<Api::DrawFamily>(f));
		impl->familyRenderState.Publish(std::move(state));
	}

	const FamilyRenderState* IndirectDraws::FamilyInputs() const
	{
		return impl ? impl->familyInputs.get() : nullptr;
	}

	void IndirectDraws::DecideDrawFamilies(std::uint32_t a_frame)
	{
		// One render state for the whole decision.
		impl->familyInputs = impl->familyRenderState.Load();
		auto* scene = impl->scene.get();
		// The world map opened in an interior shows none of the families' objects, and an interior's graph has no passes for them.
		const auto& update = Snapshot::Building();
		const bool exterior = !Util::IsGameInterior() && !(update && update->engine.interior);
		for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f) {
			const auto& entry = Extensions::DrawFamilies()[f];
			const auto family = static_cast<Api::DrawFamily>(f);
			// Without claims no family is drawn.
			bool owned = false, waits = false, empty = false, expected = false, building = false, failed = false;
			FamilyBuild build;
			// The CPU pipeline draws a family only through its main.direct.
			if (scene && Draws::FamilySetUp(*scene, family) && !Scene::FrameView::Get().NotDrawingYet() &&
				(!Draws::CpuFrame() || entry.main.direct)) {
				owned = entry.frame.decide({ a_frame, scene, family, &build, &waits, &empty });
				// Asked before there is anything to draw: the engine attaches tree LOD and grass in game updates that an open loading menu stops.
				if (exterior && !build.asked)
					build = AskFamily(family);
				if (!build.program)
					DrawPipelines::Get().UseFamily(family, false);
				expected = exterior && build.program;
				if (expected) {
					failed = build.failed;
					building = !failed && !(build.built && build.recorded);
				}
			}
			impl->familyState[f].store(static_cast<std::uint8_t>((owned ? Impl::kFamilyOwned : 0) | (!owned && waits ? Impl::kFamilyWaiting : 0) |
																 (!owned && empty ? Impl::kFamilyEmpty : 0) | (expected ? Impl::kFamilyExpected : 0) |
																 (building ? Impl::kFamilyBuilding : 0) | (failed ? Impl::kFamilyFailed : 0)),
				std::memory_order_release);
		}
	}

	bool IndirectDraws::DrawFamilyOwned(Api::DrawFamily a_family) const
	{
		return impl && (impl->FamilyState(static_cast<std::size_t>(a_family)) & Impl::kFamilyOwned);
	}

	std::uint32_t IndirectDraws::DrawFamiliesNotReady() const
	{
		if (!impl)
			return 0u;
		std::uint32_t count = 0;
		for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f) {
			bool notReady = impl->FamilyState(f) & (Impl::kFamilyWaiting | Impl::kFamilyBuilding);
			for (std::size_t v = 0; v < Extensions::Views().views.size() && !notReady; ++v)
				notReady = impl->View(Api::ViewSetAt(v)).faces[f].building.load(std::memory_order_acquire);
			count += notReady ? 1u : 0u;
		}
		return count;
	}
}
