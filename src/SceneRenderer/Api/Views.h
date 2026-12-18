#pragma once

// View sets: views Core's view machinery draws from the scene list, registered by features at install. A set may draw an engine
// view in the engine's place.
// Also the feature's work at a view's engine points, and the engine roots a covered view's faces draw instead of the engine.

#include "SceneRenderer/Api/Settings.h"
#include "SceneRenderer/Api/ViewCommon.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace SceneRenderer::Api
{
	// Defined in SceneRenderer/Extensions/Views.h.
	class ViewCoverage;
	class ViewRootCapture;

	/** @brief How many view sets an install may register. Per-set arrays in Core hold this many. */
	inline constexpr std::size_t kMaxViewSets = 4;

	/**
	 * @brief A view set, as InstallContext::RegisterView handed it out: an index in registration order, fixed for the process.
	 * Default-constructed, it names no set.
	 */
	struct ViewSetId
	{
		std::uint8_t index = 0xFF;
		constexpr bool Valid() const { return index != 0xFF; }
		constexpr explicit operator bool() const { return Valid(); }
		constexpr bool operator==(const ViewSetId&) const = default;
	};
	inline constexpr ViewSetId kNoViewSet{};
	/** @brief The set at a_index, for loops over per-set arrays. */
	constexpr ViewSetId ViewSetAt(std::size_t a_index) { return { static_cast<std::uint8_t>(a_index) }; }

	/**
	 * @brief Which of the CPU-driven pipeline's fixed view lists draws a set in CPU frames. A set with None is GPU-culled only and
	 * draws nothing in a CPU frame, because those frames record none of the view epochs' passes.
	 */
	enum class ViewCpuList : std::uint8_t
	{
		None,
		Reflection,   // cube faces drawn by the depth site
		FirstPerson,  // the depth site's first-person depth, then the first-person colour site
	};

	/** @brief How a view's entries join its set phase. */
	enum class ViewMembership : std::uint8_t
	{
		CategoryRoot,   // only entries under the view's category root, in a phase of their own
		LodTechniques,  // main-eligible slots using a LOD Lighting technique, alongside the main phase
	};
	/** @brief How a view's pipeline slots map to its forward keys. */
	struct ViewKeyRule
	{
		bool lodTechniquesOnly = false;           // only LOD Lighting technique slots get a key
		bool forwardRasterToForwardPart = false;  // forward slots get no key because the view's forward part draws them
		// The view's own ForwardPipelineKey bits, which the pipeline lane uses to find the key's view. At most one view may have none.
		std::uint32_t keyFlags = 0;
		// Cube faces mirror the image, so they cull front faces instead of back faces.
		bool cullBackFaces = false;
	};
	/**
	 * @brief A view's shape, which tells its epochs apart.
	 *
	 * - faces: at most Core's kMaxViewFaces.
	 * - forwardPart: a forward range sorted by the depth epoch and drawn after the buckets by the colour epoch.
	 * - depthPass: the depth epoch draws the buckets' depth pipelines into the main depth.
	 * - depthRange: the viewport's maximum depth until the view's work sets one.
	 * - frustumCull: false draws every member untested. First person needs this because its skinned bounds do not follow its camera.
	 */
	struct ViewShape
	{
		std::uint32_t faces = 1;
		bool trees = false;
		bool forwardPart = false;
		bool depthPass = false;
		std::uint32_t viewBits = 0;
		std::string_view name, prefix, blocks, target;
		struct Labels
		{
			std::string_view map, tables, latches, blocks, trees;
		} labels;
		float depthRange = 1.0f;
		bool frustumCull = true;
	};
	/** @brief Whether a view keeps its last shape when no new one is made, or drops it from the revision. */
	enum class ViewShapeLife : std::uint8_t
	{
		KeepLast,
		DropWhenNone,
	};
	/** @brief A view's render area. */
	enum class ViewArea : std::uint8_t
	{
		Target,
		MainColourViewport,
	};
	/** @brief What a view's epochs draw into. */
	enum class ViewTargetImport : std::uint8_t
	{
		ColourWithOwnDepth,
		DepthTarget,
	};

	/**
	 * @brief A view that is DCLF's. Its callbacks run once per frame.
	 *
	 * - forwardDecals: decals on the view's entries draw in the view's forward part instead of the engine.
	 * - membership: CategoryRoot also stops the hidden-chain test at the root, whose hidden bit belongs to the view.
	 * - covered: render thread at the frame's start. Returns whether the view's epochs draw its members this frame.
	 * - captureRoot: CategoryRoot only. Returns the view's root and the engine pointers it is found from.
	 */
	struct ViewContribution
	{
		bool forwardDecals = false;
		std::uint8_t phase = 0;
		ViewMembership membership = ViewMembership::LodTechniques;
		ViewKeyRule keys;
		ViewShape shape;
		ViewShapeLife life = ViewShapeLife::KeepLast;
		ViewArea area = ViewArea::Target;
		ViewTargetImport targetImport = ViewTargetImport::ColourWithOwnDepth;
		bool coveredInitially = false;
		bool (*covered)(const ViewCoverage& a_coverage) = nullptr;
		void (*captureRoot)(ViewRootCapture& a_capture) = nullptr;
		ViewCpuList cpuList = ViewCpuList::None;
	};

	/** @brief A feature's work for a view at an engine point. Runs once per frame on the render thread. */
	struct ViewWork
	{
		ViewSetId view;
		ViewPoint point = ViewPoint::Count;
		void (*run)(const ViewPointContext& a_context) = nullptr;
	};

	/**
	 * @brief An engine root a covered view's faces can draw instead of the engine. The engine's add-root call is skipped for it.
	 * Each root has one owner, either a draw family's faces or a view root contribution.
	 */
	enum class ViewRoot : std::uint8_t
	{
		LodLandAndObjects,
		LodTrees,
		Count,
	};
	/** @brief a_root's bit in a view's owned roots word. */
	inline constexpr std::uint32_t ViewRootBit(ViewRoot a_root) { return 1u << static_cast<std::uint32_t>(a_root); }

	// Defined in SceneRenderer/Extensions/Views.h.
	class ViewRootFrame;

	/** @brief Says whether a covered view's faces draw a root's members. owned reads only registered data, never the engine. */
	struct ViewRootContribution
	{
		ViewRoot root = ViewRoot::Count;
		bool (*owned)(const ViewRootFrame& a_frame) = nullptr;
	};

	// Defined in SceneRenderer/Extensions/Views.h.
	class CullHiddenNodes;

	/** @brief Whether a cull hidden source lists its nodes with their current hidden bit, or always as hidden. */
	enum class CullHiddenBit : std::uint8_t
	{
		AsNow,
		Hidden,
	};

	/**
	 * @brief Engine nodes whose hidden bit the engine toggles around the views within a frame.
	 * The frame capture records the bit the views will see, and membership reads that instead of the live bit.
	 */
	struct CullHiddenSource
	{
		CullHiddenBit bit = CullHiddenBit::AsNow;
		void (*nodes)(CullHiddenNodes& a_nodes) = nullptr;
	};
}
