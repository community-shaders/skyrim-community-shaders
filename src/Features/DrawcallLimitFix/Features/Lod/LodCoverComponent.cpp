// The scene side of the LOD covers. An event names a cover's reference roots. The cover is drawn once every geometry under them is a
// member of the set or will never be one, as the commit that decides it finds.

#include "Features/DrawcallLimitFix/Features/Lod/LodCoverComponent.h"

#include "Features/DrawcallLimitFix/Features/Lod/LodCovers.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Scene/Model/Eligibility.h"

#include <ankerl/unordered_dense.h>

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace DCLF::Features::Lod::Covers
{
	namespace
	{
		using CoverContext = Api::CoordinatorComponentContext;

		struct WaitingCover
		{
			std::vector<const void*> geometries;  // not drawn yet
			std::vector<const void*> drawn;       // found drawn. One can leave the set again while the cover waits for the others
			std::vector<const void*> unresolved;  // roots whose geometries are not all known yet
		};

		/** @brief Scene lane only. */
		struct CoverState
		{
			ankerl::unordered_dense::map<std::uint64_t, WaitingCover> waiting;
			std::uint64_t named = 0, namedEmpty = 0, geometries = 0, untracked = 0;
		};

		std::shared_ptr<void> MakeCoverState() { return std::make_shared<CoverState>(); }

		bool CoverGeometryDrawn(const CoverContext& a_context, const void* a_geometry)
		{
			const auto entry = a_context.TrackedStateOf(a_geometry);
			if (!entry.tracked)
				return true;  // detached since
			if (!entry.classified || entry.leafWaiting)
				return false;
			// An entry can be held out on purpose, as a glow sprite that Light Limit Fix draws as a light. It may never join the set.
			if (static_cast<Ineligible>(entry.reason) != Ineligible::None || entry.veto == Api::kVetoHold)
				return true;
			return entry.resident && !entry.waiting && !entry.veto;
		}

		template <class Test>
		void MoveWhere(std::vector<const void*>& a_from, std::vector<const void*>& a_to, Test&& a_test)
		{
			std::erase_if(a_from, [&](const void* a_geometry) {
				if (!a_test(a_geometry))
					return false;
				a_to.push_back(a_geometry);
				return true;
			});
		}

		void ApplyCover(const CoverContext& a_context, Api::EngineChannelId a_channel, const Api::Stacked& a_event)
		{
			if (a_channel != coverChannel)
				return;
			auto& state = a_context.State<CoverState>();
			if (a_event.token & kClosedCover) {
				state.waiting.erase(a_event.token & ~kClosedCover);
				return;
			}
			// Only noted here: the attaches of the event's own batch get their entries after its events, so none is known yet.
			auto& cover = state.waiting[a_event.token];
			cover.unresolved.assign(a_event.pinned.begin(), a_event.pinned.end());
			++state.named;
			state.namedEmpty += a_event.pinned.empty() ? 1u : 0u;
			// The commit calls settle while a cover waits.
			a_context.SetCommitLive(true);
		}

		/** @brief Lists the geometries of the roots that are all there. */
		void ResolveRoots(const CoverContext& a_context, CoverState& a_state, WaitingCover& a_cover)
		{
			std::vector<const void*> found;
			std::erase_if(a_cover.unresolved, [&](const void* a_root) {
				found.clear();
				const auto subtree = a_context.SubtreeEntries(a_root, found);
				if (subtree.left)
					return true;
				if (subtree.lacking || !subtree.placed)
					return false;
				// Its batch is applied and it has a place, so a geometry without an entry was refused one for good. The scene never draws it.
				a_state.untracked += subtree.untracked;
				a_state.geometries += found.size();
				a_cover.geometries.insert(a_cover.geometries.end(), found.begin(), found.end());
				return true;
			});
		}

		/** @brief After each batch. A detach is only known to the mirror until the batches after it, so none is skipped. */
		void ResolveCovers(const CoverContext& a_context)
		{
			auto& state = a_context.State<CoverState>();
			for (auto& [token, cover] : state.waiting)
				ResolveRoots(a_context, state, cover);
		}

		void SettleCovers(const CoverContext& a_context, bool a_live)
		{
			if (!a_live)
				return;
			auto& state = a_context.State<CoverState>();
			std::vector<std::uint64_t> drawn;
			for (auto& [token, cover] : state.waiting) {
				// A category capture places roots without a batch.
				ResolveRoots(a_context, state, cover);
				MoveWhere(cover.geometries, cover.drawn, [&](const void* a_geometry) { return CoverGeometryDrawn(a_context, a_geometry); });
				// The LOD goes only when all of them are drawn in this same commit.
				if (cover.geometries.empty() && cover.unresolved.empty())
					MoveWhere(cover.drawn, cover.geometries, [&](const void* a_geometry) { return !CoverGeometryDrawn(a_context, a_geometry); });
				if (cover.geometries.empty() && cover.unresolved.empty())
					drawn.push_back(token);
			}
			for (const std::uint64_t token : drawn)
				state.waiting.erase(token);
			if (!drawn.empty())
				a_context.PublishDelta(std::make_shared<const std::vector<std::uint64_t>>(std::move(drawn)));
			a_context.SetCommitLive(!state.waiting.empty());
		}

		/** @brief Game thread, in the game half. The frame that installs the publication draws its covers. */
		void AdoptCovers(const Api::AdoptionContext& a_context)
		{
			for (const auto& delta : a_context.deltas)
				for (const std::uint64_t token : *static_cast<const std::vector<std::uint64_t>*>(delta.get()))
					NoteDrawn(token);
		}

		void CoverRootsLines(const CoverContext& a_context, std::string& a_text)
		{
			auto& state = a_context.State<CoverState>();
			const auto totals = Take();
			if (!totals.opened && !totals.detached && state.waiting.empty())
				return;
			std::size_t unresolved = 0;
			for (const auto& [token, cover] : state.waiting)
				unresolved += cover.unresolved.size();
			a_text += fmt::format(
				"[DCLF] LOD covers: {} opened, {} drawn (attach to the LOD's segments {:.0f} ms average, {:.0f} max), {} detached, {} segment updates; "
				"{} named with {} geometries ({} without any, {} geometries never tracked), {} waiting ({} references not all there)\n",
				totals.opened, totals.drawn, totals.averageMs, totals.maxMs, totals.detached, totals.segmentUpdates, state.named, state.geometries, state.namedEmpty,
				state.untracked, state.waiting.size(), unresolved);
			state.named = state.namedEmpty = state.geometries = state.untracked = 0;
		}
	}

	void Register(Api::InstallContext& a_context)
	{
		coverChannel = a_context.RegisterEngineChannel({ .name = "LOD covers" });
		const auto component = a_context.RegisterCoordinatorComponent({ .name = "LOD covers",
			.make = &MakeCoverState,
			.events = { .stacked = &ApplyCover, .applied = &ResolveCovers },
			.commit = { .settle = &SettleCovers },
			.adoption = { .adopt = &AdoptCovers } });
		a_context.RegisterReportLines({ .name = "LOD covers",
			.point = Api::ReportPoint::Coordinator,
			.component = component,
			.componentText = &CoverRootsLines });
		Install();
	}
}
