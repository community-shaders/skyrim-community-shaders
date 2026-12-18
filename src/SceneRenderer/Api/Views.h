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
	 * @brief The most faces a view set's shape may have. Per-face arrays in Core hold this many, and a set's buffers are made for its own
	 * count only. A set fills up to its count each frame: an unfilled face culls and draws nothing, so its recordings hold.
	 */
	inline constexpr std::uint32_t kMaxViewFaces = 24;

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

	/** @brief How a view's entries join its set phase. */
	enum class ViewMembership : std::uint8_t
	{
		CategoryRoot,   // only entries under the view's category root, in a phase of their own
		LodTechniques,  // main-eligible slots using a LOD Lighting technique, alongside the main phase
	};
	/** @brief A pipeline slot as a view set's pipeline rule sees it: the slot's key words (Scene/Model/Records.h PipelineKey). */
	struct ViewSetSlot
	{
		std::uint32_t vertexDescriptor = 0;
		std::uint32_t pixelDescriptor = 0;
		std::uint32_t rasterFlags = 0;     // PipelineRasterFlags
		std::uint32_t passDescriptor = 0;  // the Lighting technique is bits 24-29
	};
	/**
	 * @brief What a view set draws a slot with: the descriptors of its forward pipeline key. Core fills them with the slot's own, the pixel
	 * descriptor without Deferred, before it asks the rule. A rule may change them to draw the slot with another permutation.
	 */
	struct ViewSetPipeline
	{
		std::uint32_t vertexDescriptor = 0;
		std::uint32_t pixelDescriptor = 0;
	};
	/**
	 * @brief A view set's material choice per pipeline slot: false when the set does not draw the slot. Pure, since the scene lane calls it.
	 * Slots whose forward pipelines match share a bucket, so a rule that folds descriptors folds buckets too.
	 */
	using ViewSetPipelineRule = bool (*)(const ViewSetSlot& a_slot, ViewSetPipeline& a_out);

	/** @brief How a view's forward keys tell their view apart and cull. */
	struct ViewKeyRule
	{
		// The view's own ForwardPipelineKey bits, which the pipeline lane uses to find the key's view. At most one view may have none.
		std::uint32_t keyFlags = 0;
		// Cube faces mirror the image, so they cull front faces instead of back faces.
		bool cullBackFaces = false;
	};
	/**
	 * @brief A view's shape, which tells its epochs apart.
	 *
	 * - faces: at most kMaxViewFaces.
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
		// Owned targets only: a face's size. The colour target has a layer per face.
		std::uint32_t width = 0, height = 0;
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
		ColourWithOwnDepth,  // an engine colour target the feature hands to ImportViewTarget, with Core's depth
		DepthTarget,         // the main depth copy, drawn with the main colour targets
		// A colour array and a depth Core makes from the set's target formats (SetViewTargets) and its shape's size. Each face clears
		// and draws its own layer. Later passes read it as the graph resource "<prefix>.<target>".
		Owned,
		// Depth only: a depth array Core makes in the main depth's format and the shape's size, with no colour. Each face clears and
		// draws its own layer with the main depth pipelines, which leave out the pixel stage of opaque slots and keep it for
		// alpha-tested ones. Later passes read it as the graph resource "<prefix>.<target>". Only a query set without trees can
		// have one, and its pipeline rule is not used.
		OwnedDepth,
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
		// The CPU-driven pipeline draws the set in CPU frames too, in a list of its own. Without it the set is GPU-culled only and draws
		// nothing in a CPU frame, because those frames record none of the view epochs' passes. The depth site draws a set without a
		// depth pass face by face into its own target. A set with a depth pass draws its depth after main depth and its colour at the
		// first-person site, so only one such set can take part.
		bool cpuPipeline = false;
		// Null draws every slot with its own descriptors.
		ViewSetPipelineRule pipelines = nullptr;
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
