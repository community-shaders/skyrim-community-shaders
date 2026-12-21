#pragma once

// Core's side of Api/Views.h: each engine view's entry, resolved once at install, and what Core derives from them for per-object paths.
// A view no feature takes has no entry, and every per-view loop skips it. The contexts for views' callbacks and work are defined here.

#include "SceneRenderer/Api/Views.h"
#include "SceneRenderer/Extensions/ViewCommon.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RE
{
	class NiAVObject;
	class NiNode;
}

namespace SceneRenderer
{
	struct SceneTables;
	struct PipelineCatalog;
}

namespace SceneRenderer::Api
{
	/** @brief What a view's work gets at its point. */
	class ViewPointContext
	{
	public:
		std::uint32_t frame = 0;
		const SceneTables* tables = nullptr;         // the frame's installed tables
		const PipelineCatalog* catalog = nullptr;
		// EpochBefore: what the epoch's execution holds until it retires. Null at every other point.
		std::vector<std::shared_ptr<const void>>* owners = nullptr;
	};

	/**
	 * @brief Inputs for deciding a view's coverage, computed by Core at the frame's start. Side-effect free.
	 *
	 * - epochsCovered: every epoch of the view has its recording in the adopted revision, for the graph as built now.
	 * - rebuildPending: the view's resources wait for their next import because the main resources changed.
	 * - rebuildRequested: the graph is not built as the revision recorded it.
	 */
	class ViewCoverage
	{
	public:
		bool main = false;
		bool on = false;
		bool epochsCovered = false;
		bool targetImported = false;
		bool rebuildPending = false;
		bool mainResourcesCurrent = false;
		bool rebuildRequested = false;
		std::uint32_t frame = 0;
	};

	/**
	 * @brief A CategoryRoot view's root, filed under itself, or null for none this frame.
	 * The engine pointers it is found from are folded into the category signatures.
	 */
	class ViewRootCapture
	{
	public:
		RE::NiNode* root = nullptr;
		std::array<const void*, 2> inputs{};
		std::uint32_t inputCount = 0;
	};

	/** @brief What a view root contribution's owned gets: the view. */
	class ViewRootFrame
	{
	public:
		ViewSetId view;
	};

	/** @brief Where a cull hidden source lists its nodes, and whether they are listed as hidden or with their current bit. */
	class CullHiddenNodes
	{
	public:
		/** @brief Lists a_node with the source's bit. Null is ignored. */
		void Add(const RE::NiAVObject* a_node);

		std::vector<std::pair<const RE::NiAVObject*, bool>>& list;
		bool hidden = false;
	};
}

namespace SceneRenderer::Extensions
{
	inline constexpr std::size_t kViewSets = Api::kMaxViewSets;
	inline constexpr std::size_t kViewPoints = static_cast<std::size_t>(Api::ViewPoint::Count);
	inline constexpr std::size_t kViewRoots = static_cast<std::size_t>(Api::ViewRoot::Count);

	/** @brief A view's resolved entry. Every field keeps its default when no feature registered it. */
	struct ViewEntry
	{
		bool registered = false;
		bool forwardDecals = false;
		std::uint8_t phase = 0;      // the feature's own SetPhase bit
		std::uint32_t viewBit = 0;   // the feature's own kView* bit
		Api::ViewMembership membership = Api::ViewMembership::LodTechniques;
		Api::ViewKeyRule keys;
		// The shape's string views, and Core's ViewTraits, point into strings owned here.
		Api::ViewShape shape;
		std::string name, prefix, blocks, target;
		std::string pixelDefine;  // keys.pixelDefine, owned
		std::array<std::string, 5> labels;  // map, tables, latches, blocks, trees
		Api::ViewShapeLife life = Api::ViewShapeLife::KeepLast;
		Api::ViewArea area = Api::ViewArea::Target;
		Api::ViewTargetImport targetImport = Api::ViewTargetImport::ColourWithOwnDepth;
		bool coveredInitially = false;
		bool (*covered)(const Api::ViewCoverage&) = nullptr;
		void (*captureRoot)(Api::ViewRootCapture&) = nullptr;
		bool cpuPipeline = false;
		Api::ViewSetPipelineRule pipelines = nullptr;
		// Per ViewPoint, the features' work in registration order.
		std::array<std::vector<void (*)(const Api::ViewPointContext&)>, kViewPoints> work;
	};
	/** @brief Every view's entry, and what Core's per-object paths read of them. */
	struct ViewSet
	{
		std::array<ViewEntry, kViewSets> views;
		std::uint32_t count = 0;  // registered sets, from index 0
		std::uint8_t phases = 0;
		std::uint8_t rootPhases = 0;    // exclusive phases
		std::uint8_t lodPhases = 0;     // beside the main phase
		std::uint32_t viewBits = 0;
		std::uint32_t rootViewBits = 0;
		// The CategoryRoot views, in slot order.
		std::array<Api::ViewSetId, kViewSets> rootViews{};
		std::uint32_t rootCount = 0;
		// The order the set decision tests views: CategoryRoot views first, main-ready first, then the rest, each in slot order.
		std::array<Api::ViewSetId, kViewSets> decideOrder{};
		std::uint32_t decideCount = 0;
		// The view whose forward keys carry no view bits. The pipeline lane uses it for keys no other view's bits name.
		Api::ViewSetId plainKeyView = Api::kNoViewSet;
		// Per root, its view root contribution's owned, or null. A draw family's faces root is owned by the family's entry instead.
		std::array<bool (*)(const Api::ViewRootFrame&), kViewRoots> rootOwned{};
		// Roots of the view root contributions. A residue watch covers these besides the owned ones.
		std::uint32_t rootBits = 0;
		std::vector<Api::CullHiddenSource> cullHiddenSources;
	};

	namespace Detail
	{
		// Written only by ResolveViews on the main thread before DCLF's threads exist. Read-only after, so plain reads are safe.
		inline ViewSet resolvedViews;
	}

	/** @brief Any thread, after InstallFeatures. */
	inline const ViewSet& Views() { return Detail::resolvedViews; }
	/** @brief Any thread, after InstallFeatures. An entry with every default for an id that names no set. */
	inline const ViewEntry& ViewEntryOf(Api::ViewSetId a_view)
	{
		static const ViewEntry kNone{};
		return a_view.index < Views().count ? Views().views[a_view.index] : kNone;
	}
	/** @brief Any thread, after InstallFeatures. Whether a_view names a registered set. */
	inline bool ViewRegistered(Api::ViewSetId a_view) { return ViewEntryOf(a_view).registered; }
	/** @brief Any thread, after InstallFeatures. How many sets are registered. Their ids are 0 to this less one. */
	inline std::uint32_t ViewSetCount() { return Views().count; }
	/** @brief Any thread, after InstallFeatures. The set whose shape has a_name, or none. */
	inline Api::ViewSetId ViewSetNamed(std::string_view a_name)
	{
		for (std::uint32_t v = 0; v < Views().count; ++v)
			if (Views().views[v].name == a_name)
				return Api::ViewSetAt(v);
		return Api::kNoViewSet;
	}
	/** @brief Any thread, after InstallFeatures. Whether the CPU pipeline draws a_view in CPU frames. */
	inline bool ViewInCpuPipeline(Api::ViewSetId a_view)
	{
		return ViewRegistered(a_view) && Views().views[a_view.index].cpuPipeline;
	}
	/** @brief Main thread, once, at the end of InstallFeatures. Resolves the views, their work, the view roots and the cull hidden sources. */
	void ResolveViews(std::span<const Api::ViewContribution> a_views, std::span<const Api::ViewWork> a_work,
		std::span<const Api::ViewRootContribution, kViewRoots> a_roots, std::span<const Api::CullHiddenSource> a_cullHidden);

	/** @brief Render thread, at the frame's start. Appends every cull hidden source's nodes. The caller sorts the list. */
	void CollectCullHidden(std::vector<std::pair<const RE::NiAVObject*, bool>>& a_list);

	/**
	 * @brief Any thread, after InstallFeatures. The view a forward key belongs to: the view whose bits it carries, or else the plain key view.
	 * Its targets and culling are that view's.
	 */
	inline Api::ViewSetId ForwardKeyView(std::uint32_t a_flags)
	{
		const auto& views = Views();
		for (std::size_t v = 0; v < kViewSets; ++v) {
			const std::uint32_t bits = views.views[v].keys.keyFlags;
			if (views.views[v].registered && bits && (a_flags & bits) == bits)
				return Api::ViewSetAt(v);
		}
		return views.plainKeyView;
	}

	/** @brief Whether decals on a_view's entries draw in its forward part. */
	inline bool ViewForwardDecals(Api::ViewSetId a_view)
	{
		return ViewEntryOf(a_view).forwardDecals;
	}
}
