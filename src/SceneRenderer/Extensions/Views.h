#pragma once

// A view no feature takes has no entry, and every per-view loop skips it.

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
	class ViewPointContext
	{
	public:
		std::uint32_t frame = 0;
		const SceneTables* tables = nullptr;  // the frame's installed tables
		const PipelineCatalog* catalog = nullptr;
		// In EpochBefore, what the epoch's execution holds until it retires. Null at every other point.
		std::vector<std::shared_ptr<const void>>* owners = nullptr;
	};

	// What Core computes at the frame's start for deciding a view's coverage.
	class ViewCoverage
	{
	public:
		bool main = false;
		bool on = false;
		bool epochsCovered = false;  // every epoch of the view has its recording in the adopted revision, for the graph as built now
		bool targetImported = false;
		bool rebuildPending = false;  // the main resources changed, so the view's wait for their next import
		bool mainResourcesCurrent = false;
		std::uint32_t frame = 0;
	};

	// A CategoryRoot view's root, filed under itself, or null for none this frame. The engine pointers it is found from are folded into
	// the category signatures.
	class ViewRootCapture
	{
	public:
		RE::NiNode* root = nullptr;
		std::array<const void*, 2> inputs{};
		std::uint32_t inputCount = 0;
	};

	class ViewRootFrame
	{
	public:
		ViewSetId view;
	};

	class CullHiddenNodes
	{
	public:
		// Null is ignored.
		void Add(const RE::NiAVObject* a_node);

		std::vector<std::pair<const RE::NiAVObject*, bool>>& list;
		bool hidden = false;  // list them as hidden, not with their current bit
	};
}

namespace SceneRenderer::Extensions
{
	inline constexpr std::size_t kViewSets = Api::kMaxViewSets;
	inline constexpr std::size_t kViewPoints = static_cast<std::size_t>(Api::ViewPoint::Count);
	inline constexpr std::size_t kViewRoots = static_cast<std::size_t>(Api::ViewRoot::Count);

	struct ViewEntry : Api::ViewContribution
	{
		bool registered = false;
		// The feature's own kView* bit. Without a phase the set owns no bit: its view bits only query other owners' bits.
		std::uint32_t viewBit = 0;
		std::array<std::vector<void (*)(const Api::ViewPointContext&)>, kViewPoints> work;
	};
	struct ViewSet
	{
		std::array<ViewEntry, kViewSets> views;
		std::uint32_t count = 0;  // registered sets, from index 0
		std::uint8_t phases = 0;
		std::uint8_t rootPhases = 0;  // exclusive phases
		std::uint8_t lodPhases = 0;   // beside the main phase
		std::uint32_t viewBits = 0;
		// The CategoryRoot views, in slot order.
		std::array<Api::ViewSetId, kViewSets> rootViews{};
		std::uint32_t rootCount = 0;
		// The order the set decision tests views: CategoryRoot views first.
		std::array<Api::ViewSetId, kViewSets> decideOrder{};
		std::uint32_t decideCount = 0;
		// The view whose forward keys carry no view bits.
		Api::ViewSetId plainKeyView = Api::kNoViewSet;
		// Per root, its view root contribution's owned, or null. A draw family's faces root is owned by the family's entry instead.
		std::array<bool (*)(const Api::ViewRootFrame&), kViewRoots> rootOwned{};
		std::vector<Api::CullHiddenSource> cullHiddenSources;
	};

	namespace Detail
	{
		inline ViewSet resolvedViews;
	}

	inline const ViewSet& Views() { return Detail::resolvedViews; }
	// An entry with every default for an id that names no set.
	inline const ViewEntry& ViewEntryOf(Api::ViewSetId a_view)
	{
		static const ViewEntry kNone{};
		return a_view.index < Views().count ? Views().views[a_view.index] : kNone;
	}
	inline bool ViewRegistered(Api::ViewSetId a_view) { return ViewEntryOf(a_view).registered; }
	// Set ids are 0 to this less one.
	inline std::uint32_t ViewSetCount() { return Views().count; }
	inline Api::ViewSetId ViewSetNamed(std::string_view a_name)
	{
		for (std::uint32_t v = 0; v < Views().count; ++v)
			if (Views().views[v].shape.name == a_name)
				return Api::ViewSetAt(v);
		return Api::kNoViewSet;
	}
	// Whether the CPU pipeline draws a_view in CPU frames.
	inline bool ViewInCpuPipeline(Api::ViewSetId a_view)
	{
		return ViewRegistered(a_view) && Views().views[a_view.index].cpuPipeline;
	}
	void ResolveViews(std::span<const Api::ViewContribution> a_views, std::span<const Api::ViewWork> a_work,
		std::span<const Api::ViewRootContribution, kViewRoots> a_roots, std::span<const Api::CullHiddenSource> a_cullHidden);

	// Render thread, at the frame's start. The caller sorts the list.
	void CollectCullHidden(std::vector<std::pair<const RE::NiAVObject*, bool>>& a_list);

	// The view whose bits a forward key carries, or else the plain key view. The key's targets and culling are that view's.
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

	// Whether decals on a_view's entries draw in its forward part.
	inline bool ViewForwardDecals(Api::ViewSetId a_view)
	{
		return ViewEntryOf(a_view).shape.OverMainView();
	}
}
