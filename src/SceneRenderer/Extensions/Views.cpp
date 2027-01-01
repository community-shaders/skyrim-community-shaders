#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/Refuse.h"
#include "SceneRenderer/Render/Internal.h"

namespace SceneRenderer::Api
{
	std::span<const std::string_view> ViewStages(ViewTargets a_targets)
	{
		static constexpr std::string_view kFaces[] = { "view.build-draws", "view.faces" };
		static constexpr std::string_view kDepthThenColour[] = { "view.build-draws", "view.depth", "view.colour" };
		return a_targets == ViewTargets::MainView ? std::span<const std::string_view>(kDepthThenColour) : std::span<const std::string_view>(kFaces);
	}
}

namespace SceneRenderer::Extensions
{
	namespace
	{
		void DeriveViewPhases(ViewSet& a_set)
		{
			for (const auto& entry : a_set.views) {
				const bool root = entry.membership == Api::ViewMembership::CategoryRoot;
				a_set.phases |= entry.phase;
				(root ? a_set.rootPhases : a_set.lodPhases) |= entry.phase;
				a_set.viewBits |= entry.viewBit;
			}
		}

		// CategoryRoot views are decided first.
		void DeriveOrders(ViewSet& a_set)
		{
			for (const bool root : { true, false })
				for (std::size_t v = 0; v < a_set.views.size(); ++v) {
					const auto& entry = a_set.views[v];
					if (!entry.phase || (entry.membership == Api::ViewMembership::CategoryRoot) != root)
						continue;
					if (root)
						a_set.rootViews[a_set.rootCount++] = Api::ViewSetAt(v);
					a_set.decideOrder[a_set.decideCount++] = Api::ViewSetAt(v);
				}
		}

		// Finds the view whose forward keys carry no view bits.
		void DeriveForwardKeyViews(ViewSet& a_set)
		{
			constexpr std::uint32_t coreBits = ForwardPipelineKey::kForwardTwoSided | ForwardPipelineKey::kForwardTreeLod | ForwardPipelineKey::kForwardLines;
			std::uint32_t claimed = coreBits;
			for (std::size_t v = 0; v < a_set.views.size(); ++v) {
				const auto& entry = a_set.views[v];
				if (!entry.registered)
					continue;
				const std::uint32_t bits = entry.keys.keyFlags;
				if (bits & claimed)
					Refuse("view {}'s forward key flags {:#x} overlap Core's or another view's", v, bits);
				claimed |= bits;
				if (bits)
					continue;
				if (a_set.plainKeyView != Api::kNoViewSet)
					Refuse("views {} and {} both have forward keys without key flags", a_set.plainKeyView.index, v);
				a_set.plainKeyView = Api::ViewSetAt(v);
			}
		}
	}

	void ResolveViews(std::span<const Api::ViewContribution> a_views, std::span<const Api::ViewWork> a_work,
		std::span<const Api::ViewRootContribution, kViewRoots> a_roots, std::span<const Api::CullHiddenSource> a_cullHidden)
	{
		ViewSet set;
		set.count = static_cast<std::uint32_t>(a_views.size());
		for (std::uint32_t v = 0; v < set.count; ++v)
			set.views[v] = { a_views[v], true, a_views[v].phase ? a_views[v].shape.viewBits : 0u };
		// The CPU pipeline draws a set with a depth pass at the first-person site, which has room for one. A set drawn face by face
		// needs an imported target: an owned one is made by the graph, which CPU frames do not record.
		std::uint32_t cpuDepthPasses = 0;
		for (std::uint32_t v = 0; v < set.count; ++v) {
			const auto& entry = set.views[v];
			if (!entry.cpuPipeline)
				continue;
			if (entry.shape.OverMainView() ? ++cpuDepthPasses > 1 : entry.shape.targets != Api::ViewTargets::EngineColour)
				Refuse(
					"view set {} asks for the CPU pipeline, which draws only one set with a depth pass and "
					"draws faces only into a colour target the feature imports",
					entry.shape.name);
		}
		for (const auto& work : a_work) {
			if (work.view.index >= set.count)
				Refuse("work was registered for view set {}, which no feature registered", work.view.index);
			set.views[work.view.index].work[static_cast<std::size_t>(work.point)].push_back(work.run);
		}
		DeriveViewPhases(set);
		DeriveOrders(set);
		DeriveForwardKeyViews(set);
		for (std::size_t r = 0; r < kViewRoots; ++r)
			set.rootOwned[r] = a_roots[r].root < Api::ViewRoot::Count ? a_roots[r].owned : nullptr;
		set.cullHiddenSources.assign(a_cullHidden.begin(), a_cullHidden.end());
		Detail::resolvedViews = std::move(set);
	}

	void CollectCullHidden(std::vector<std::pair<const RE::NiAVObject*, bool>>& a_list)
	{
		for (const auto& source : Views().cullHiddenSources) {
			Api::CullHiddenNodes nodes{ a_list, source.bit == Api::CullHiddenBit::Hidden };
			source.nodes(nodes);
		}
	}
}

namespace SceneRenderer::Api
{
	void CullHiddenNodes::Add(const RE::NiAVObject* a_node)
	{
		// A Hidden source's bit is not read, as for FirstPerson's skeleton, which is hidden for every view the scene serves.
		if (a_node)
			list.emplace_back(a_node, hidden || Engine::IsHidden(a_node));
	}
}
