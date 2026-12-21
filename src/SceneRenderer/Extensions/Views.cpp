// The views' entries: the features' contributions and work, and what the per-object paths read of them.

// Internal.h first, because volk must precede every Vulkan header in the translation unit.
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "RenderGraph/Fatal.h"

namespace SceneRenderer::Api
{
	std::span<const std::string_view> ViewPipelineStages(const ViewPipeline& a_pipeline)
	{
		// Every config's list, made once: two culls (TwoPass or not) by three depths by two colours.
		constexpr std::size_t kMost = 6;
		struct Stages
		{
			std::array<std::string_view, kMost> keys{};
			std::size_t count = 0;
		};
		static const auto kStages = [] {
			std::array<Stages, 2 * 3 * 2> all{};
			for (std::size_t c = 0; c < all.size(); ++c) {
				const bool twoPass = c / 6 != 0;
				const auto depth = static_cast<ViewPipeline::Depth>((c / 2) % 3);
				const auto colour = static_cast<ViewPipeline::Colour>(c % 2);
				auto& stages = all[c];
				const auto add = [&](std::string_view a_key) { stages.keys[stages.count++] = a_key; };
				const bool depthStage = depth != ViewPipeline::Depth::None, colourStage = colour != ViewPipeline::Colour::None;
				add("view.build-draws");
				if (depthStage)
					add("view.depth");
				else if (colourStage)
					add("view.faces");
				if (twoPass) {
					add("view.hzb");
					add("view.retest");
					if (depthStage)
						add("view.depth-phase2");
					else if (colourStage)
						add("view.faces-phase2");
				}
				if (depthStage && colourStage)
					add("view.colour");
			}
			return all;
		}();
		const std::size_t c = (a_pipeline.cull == ViewPipeline::Cull::TwoPass ? 6u : 0u) + static_cast<std::size_t>(a_pipeline.depth) % 3 * 2 +
		                      static_cast<std::size_t>(a_pipeline.colour) % 2;
		return std::span(kStages[c].keys.data(), kStages[c].count);
	}
}

namespace SceneRenderer::Extensions
{
	namespace
	{
		ViewEntry& EntryOf(ViewSet& a_set, Api::ViewSetId a_view) { return a_set.views[a_view.index]; }
		auto& WorkAt(ViewEntry& a_entry, Api::ViewPoint a_point) { return a_entry.work[static_cast<std::size_t>(a_point)]; }

		/** @brief Copies a shape into an entry with its strings. PointShape points the views at them once the entry is in place. */
		void SetShape(ViewEntry& a_entry, const Api::ViewShape& a_shape)
		{
			a_entry.shape = a_shape;
			a_entry.name = a_shape.name;
			a_entry.prefix = a_shape.prefix;
			a_entry.blocks = a_shape.blocks;
			a_entry.target = a_shape.target;
			a_entry.labels = { std::string(a_shape.labels.map), std::string(a_shape.labels.tables), std::string(a_shape.labels.latches),
				std::string(a_shape.labels.blocks), std::string(a_shape.labels.trees) };
		}

		void PointShape(ViewEntry& a_entry)
		{
			auto& shape = a_entry.shape;
			shape.name = a_entry.name;
			shape.prefix = a_entry.prefix;
			shape.blocks = a_entry.blocks;
			shape.target = a_entry.target;
			a_entry.keys.pixelDefine = a_entry.pixelDefine;
			shape.labels = { a_entry.labels[0], a_entry.labels[1], a_entry.labels[2], a_entry.labels[3], a_entry.labels[4] };
		}

		/** @brief Copies a feature's contribution into its view's entry. */
		void FillRegistered(ViewEntry& a_entry, const Api::ViewContribution& a_view)
		{
			a_entry.registered = true;
			a_entry.forwardDecals = a_view.forwardDecals;
			a_entry.phase = a_view.phase;
			// A set without a phase owns no bit: its view bits are a query of other owners' bits.
			a_entry.viewBit = a_view.phase ? a_view.shape.viewBits : 0u;
			a_entry.membership = a_view.membership;
			a_entry.keys = a_view.keys;
			a_entry.pixelDefine = a_view.keys.pixelDefine;
			SetShape(a_entry, a_view.shape);
			a_entry.life = a_view.life;
			a_entry.area = a_view.area;
			a_entry.targetImport = a_view.targetImport;
			a_entry.coveredInitially = a_view.coveredInitially;
			a_entry.covered = a_view.covered;
			a_entry.captureRoot = a_view.captureRoot;
			a_entry.cpuPipeline = a_view.cpuPipeline;
			a_entry.pipelines = a_view.pipelines;
		}

		/** @brief The set's phases and view bits from its entries. */
		void DeriveViewPhases(ViewSet& a_set)
		{
			for (const auto& entry : a_set.views) {
				const bool root = entry.membership == Api::ViewMembership::CategoryRoot;
				a_set.phases |= entry.phase;
				(root ? a_set.rootPhases : a_set.lodPhases) |= entry.phase;
				a_set.viewBits |= entry.viewBit;
				a_set.rootViewBits |= root ? entry.viewBit : 0u;
			}
		}

		/** @brief The root views, and the decision order with CategoryRoot views first, in slot order. */
		void DeriveOrders(ViewSet& a_set)
		{
			for (std::size_t v = 0; v < a_set.views.size(); ++v) {
				const auto& entry = a_set.views[v];
				const auto view = Api::ViewSetAt(v);
				if (!entry.phase)
					continue;
				if (entry.membership == Api::ViewMembership::CategoryRoot) {
					a_set.rootViews[a_set.rootCount++] = view;
					a_set.decideOrder[a_set.decideCount++] = view;
				}
			}
			for (std::size_t v = 0; v < a_set.views.size(); ++v)
				if (a_set.views[v].phase && a_set.views[v].membership != Api::ViewMembership::CategoryRoot)
					a_set.decideOrder[a_set.decideCount++] = Api::ViewSetAt(v);
		}

		/** @brief The view for forward keys without view bits. Fails the install for bits that clash, or a second view with none. */
		void DeriveForwardKeyViews(ViewSet& a_set)
		{
			constexpr std::uint32_t coreBits = ForwardPipelineKey::kForwardTwoSided | ForwardPipelineKey::kForwardTreeLod;
			std::uint32_t claimed = coreBits;
			for (std::size_t v = 0; v < a_set.views.size(); ++v) {
				const auto& entry = a_set.views[v];
				if (!entry.registered)
					continue;
				const std::uint32_t bits = entry.keys.keyFlags;
				if (bits & claimed)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("view {}'s forward key flags {:#x} overlap Core's or another view's", static_cast<std::uint32_t>(v), bits));
				claimed |= bits;
				if (bits)
					continue;
				if (a_set.plainKeyView != Api::kNoViewSet)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("views {} and {} both have forward keys without key flags", a_set.plainKeyView.index, v));
				a_set.plainKeyView = Api::ViewSetAt(v);
			}
		}
	}

	void ResolveViews(std::span<const Api::ViewContribution> a_views, std::span<const Api::ViewWork> a_work,
		std::span<const Api::ViewRootContribution, kViewRoots> a_roots, std::span<const Api::CullHiddenSource> a_cullHidden)
	{
		static bool once = false;
		if (std::exchange(once, true))
			::RenderGraph::Fatal("Drawcall Limit Fix", "the views were resolved twice");
		ViewSet set;
		if (a_views.size() > kViewSets)
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} view sets were registered, past Api::kMaxViewSets ({}): grow it first", a_views.size(), kViewSets));
		set.count = static_cast<std::uint32_t>(a_views.size());
		for (std::uint32_t v = 0; v < set.count; ++v)
			FillRegistered(set.views[v], a_views[v]);
		// The CPU pipeline draws a set with a depth pass at the first-person site, which has room for one. A set drawn face by face
		// needs a target the depth site can import: an owned one is made by the graph, which CPU frames do not record.
		std::uint32_t cpuDepthPasses = 0;
		for (std::uint32_t v = 0; v < set.count; ++v) {
			const auto& entry = set.views[v];
			if (!entry.cpuPipeline)
				continue;
			if (entry.shape.pipeline.depth == Api::ViewPipeline::Depth::Main ? ++cpuDepthPasses > 1 : entry.targetImport != Api::ViewTargetImport::ColourWithOwnDepth)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("view set {} asks for the CPU pipeline, which draws only one set with a depth pass and "
					"draws faces only into a colour target the feature imports", entry.name));
		}
		for (const auto& work : a_work) {
			if (work.view.index >= set.count)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("work was registered for view set {}, which no feature registered", work.view.index));
			auto& entry = EntryOf(set, work.view);
			if (!entry.registered)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("work was registered for view set {}, which no feature contributes", work.view.index));
			WorkAt(entry, work.point).push_back(work.run);
		}
		DeriveViewPhases(set);
		DeriveOrders(set);
		DeriveForwardKeyViews(set);
		for (std::size_t r = 0; r < kViewRoots; ++r) {
			set.rootOwned[r] = a_roots[r].root < Api::ViewRoot::Count ? a_roots[r].owned : nullptr;
			set.rootBits |= set.rootOwned[r] ? Api::ViewRootBit(static_cast<Api::ViewRoot>(r)) : 0u;
		}
		set.cullHiddenSources.assign(a_cullHidden.begin(), a_cullHidden.end());
		Detail::resolvedViews = std::move(set);
		// Point the shapes' views at the strings where they now live.
		for (auto& entry : Detail::resolvedViews.views)
			PointShape(entry);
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
