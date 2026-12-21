// The scene side of the LOD covers. An event names a cover's reference roots. The cover is drawn once every geometry under them is a
// member of the set or will never be one, as the commit that decides it finds.

#include "Features/DrawcallLimitFix/Features/Lod/LodCoverComponent.h"

#include "Features/DrawcallLimitFix/Features/Lod/LodCovers.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Scene/Model/Eligibility.h"

#include <ankerl/unordered_dense.h>

#include <memory>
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
			std::vector<const void*> unmirrored;  // roots the mirror held no record of
		};

		/** @brief Scene lane only. */
		struct CoverState
		{
			ankerl::unordered_dense::map<std::uint64_t, WaitingCover> waiting;
			std::uint64_t named = 0, namedEmpty = 0, geometries = 0;
		};

		std::shared_ptr<void> MakeCoverState() { return std::make_shared<CoverState>(); }

		bool CoverGeometryDrawn(const CoverContext& a_context, const void* a_geometry)
		{
			const auto entry = a_context.TrackedStateOf(a_geometry);
			if (!entry.tracked)
				return true;  // detached since
			if (!entry.classified || entry.leafWaiting)
				return false;
			const auto reason = static_cast<Ineligible>(entry.reason);
			if (reason != Ineligible::None && !Eligibility::DeferredToAccumulate(reason))
				return true;
			return entry.resident && !entry.waitCause && !entry.veto;
		}

		void ApplyCover(const CoverContext& a_context, Api::EngineChannelId a_channel, const Api::Stacked& a_event)
		{
			if (a_channel != coverChannel)
				return;
			auto& state = a_context.State<CoverState>();
			auto& cover = state.waiting[a_event.token];
			for (const void* root : a_event.pinned) {
				bool lacking = false;
				a_context.SubtreeEntries(root, cover.geometries, lacking);
				if (lacking)
					cover.unmirrored.push_back(root);
			}
			++state.named;
			state.namedEmpty += a_event.pinned.empty() ? 1u : 0u;
			state.geometries += cover.geometries.size();
			// The commit calls settle while a cover waits.
			a_context.SetCommitLive(true);
		}

		void SettleCovers(const CoverContext& a_context, bool a_live)
		{
			if (!a_live)
				return;
			auto& state = a_context.State<CoverState>();
			std::vector<std::uint64_t> drawn;
			for (auto& [token, cover] : state.waiting) {
				std::erase_if(cover.unmirrored, [&](const void* a_root) {
					bool lacking = false;
					a_context.SubtreeEntries(a_root, cover.geometries, lacking);
					return !lacking;
				});
				std::erase_if(cover.geometries, [&](const void* a_geometry) { return CoverGeometryDrawn(a_context, a_geometry); });
				if (cover.geometries.empty() && cover.unmirrored.empty())
					drawn.push_back(token);
			}
			for (const std::uint64_t token : drawn)
				state.waiting.erase(token);
			if (!drawn.empty())
				a_context.PublishDelta(std::make_shared<const std::vector<std::uint64_t>>(std::move(drawn)));
			a_context.SetCommitLive(!state.waiting.empty());
		}

		/** @brief Render thread. The frame that installs the publication draws its covers. */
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
			a_text += fmt::format(
				"[DCLF] LOD covers: {} opened, {} drawn (attach to the LOD's segments {:.0f} ms average, {:.0f} max), {} detached, {} segment updates; "
				"{} named with {} geometries ({} without any), {} waiting\n",
				totals.opened, totals.drawn, totals.averageMs, totals.maxMs, totals.detached, totals.segmentUpdates, state.named, state.geometries, state.namedEmpty,
				state.waiting.size());
			state.named = state.namedEmpty = state.geometries = 0;
		}
	}

	void Register(Api::InstallContext& a_context)
	{
		coverChannel = a_context.RegisterEngineChannel({ .name = "LOD covers",
			.kind = Api::ChannelKind::SceneStack,
			.apply = Api::ChannelApply::AfterBatch,
			.wake = Api::WakeSource::Pass });
		const auto component = a_context.RegisterCoordinatorComponent({ .name = "LOD covers",
			.make = &MakeCoverState,
			.events = { .stacked = &ApplyCover },
			.commit = { .settle = &SettleCovers },
			.adoption = { .adopt = &AdoptCovers } });
		a_context.RegisterReportLines({ .name = "LOD covers",
			.point = Api::ReportPoint::SceneCoordinatorSegments,
			.component = component,
			.componentText = &CoverRootsLines });
		Install();
	}
}
