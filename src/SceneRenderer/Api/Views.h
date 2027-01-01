#pragma once

// View sets: views drawn from the scene list, possibly in the engine's place, and the work a feature does for them at engine points.

#include "SceneRenderer/Api/ProgramKey.h"
#include "SceneRenderer/Api/ViewCommon.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace SceneRenderer::Api
{
	class ViewCoverage;
	class ViewRootCapture;

	/** @brief The most view sets an install may register. The features have three: the reflection cube, first person and the terrain bake. */
	inline constexpr std::size_t kMaxViewSets = 4;
	/** @brief The most faces a set may have. A face the set leaves unfilled culls and draws nothing, so its recordings hold. */
	inline constexpr std::uint32_t kMaxViewFaces = 24;

	/** @brief A registered view set: its index in registration order. */
	struct ViewSetId
	{
		std::uint8_t index = 0xFF;
		constexpr bool Valid() const { return index != 0xFF; }
		constexpr explicit operator bool() const { return Valid(); }
		constexpr bool operator==(const ViewSetId&) const = default;
	};
	inline constexpr ViewSetId kNoViewSet{};
	constexpr ViewSetId ViewSetAt(std::size_t a_index) { return { static_cast<std::uint8_t>(a_index) }; }

	/** @brief How a view's entries join its set phase. */
	enum class ViewMembership : std::uint8_t
	{
		CategoryRoot,   // only entries under the view's category root, in a phase of their own
		LodTechniques,  // main-eligible slots using a LOD Lighting technique, alongside the main phase
	};
	/**
	 * @brief The descriptors a view set draws a slot with. Core fills in the slot's own, the pixel descriptor without Deferred, and the
	 * rule may change them to draw the slot with another permutation.
	 */
	struct ViewSetPipeline
	{
		std::uint32_t vertexDescriptor = 0;
		std::uint32_t pixelDescriptor = 0;
	};
	/** @brief Returns false when the set does not draw the slot. Pure: the scene lane calls it. */
	using ViewSetPipelineRule = bool (*)(const ProgramKey& a_key, ViewSetPipeline& a_out);

	/** @brief How a view's forward keys tell their view apart and cull. */
	struct ViewKeyRule
	{
		// The view's own ForwardPipelineKey bits. The pipeline lane finds the key's view by them, so at most one view may have none.
		std::uint32_t keyFlags = 0;
		// Cube faces mirror the image, so they cull front faces instead.
		bool cullBackFaces = false;
		// A define for the view's Lighting pixel stages, for a view that writes something other than shaded colour.
		std::string_view pixelDefine;
	};
	/** @brief What a view set's faces draw into. The rest of how they are drawn follows from it. */
	enum class ViewTargets : std::uint8_t
	{
		// An engine colour target the feature hands to ImportViewTarget, with Core's depth. Each face culls by its frustum.
		EngineColour,
		// A colour array with a layer per face, and a depth, both made by Core and cleared by each face, which culls by its frustum. Later passes
		// read the array as "<prefix>.<target>". A feature whose own passes read it may make the array itself (IndirectDraws::SetViewOwnedTarget).
		Owned,
		// The main depth, then the main colour targets, in the main colour viewport. Every member is drawn untested, because skinned bounds do
		// not follow such a view's camera. The view has blended draws and decals of its own, which the CPU pipeline sorts and draws after the
		// buckets, and its shape goes when it has no members.
		MainView,
	};

	/**
	 * @brief The pass keys a_targets takes, in order: view.build-draws, then view.depth and view.colour for MainView, else view.faces. The
	 * set's epochs must name each once, in this order.
	 */
	std::span<const std::string_view> ViewStages(ViewTargets a_targets);

	/** @brief A view's shape, which tells its epochs apart. depthRange is the viewport's maximum depth until the view's work sets one. */
	struct ViewShape
	{
		std::uint32_t faces = 1;
		bool trees = false;
		std::uint32_t viewBits = 0;
		std::string_view name, prefix, blocks, target;
		float depthRange = 1.0f;
		// Owned targets only: a face's size. The colour target has a layer per face.
		std::uint32_t width = 0, height = 0;
		ViewTargets targets = ViewTargets::EngineColour;
		constexpr bool OverMainView() const { return targets == ViewTargets::MainView; }
	};
	/**
	 * @brief A view that is DCLF's. Its callbacks run once per frame.
	 *
	 * - membership: CategoryRoot also stops the hidden-chain test at the root, whose hidden bit belongs to the view.
	 * - covered: render thread at the frame's start. Returns whether the view's epochs draw its members this frame.
	 * - captureRoot: CategoryRoot only. Returns the view's root and the engine pointers it is found from.
	 */
	struct ViewContribution
	{
		std::uint8_t phase = 0;
		ViewMembership membership = ViewMembership::LodTechniques;
		ViewKeyRule keys;
		ViewShape shape;
		bool (*covered)(const ViewCoverage& a_coverage) = nullptr;
		void (*captureRoot)(ViewRootCapture& a_capture) = nullptr;
		// CPU frames draw the set too, frustum-culled. Without it they draw nothing for the set, because they record none of its passes.
		// Only one MainView set can take part: its colour is drawn at the first-person site.
		bool cpuPipeline = false;
		// Null draws every slot with its own descriptors.
		ViewSetPipelineRule pipelines = nullptr;
	};

	struct ViewWork
	{
		ViewSetId view;
		ViewPoint point = ViewPoint::Count;
		void (*run)(const ViewPointContext& a_context) = nullptr;
	};

	/** @brief An engine root a covered view's faces can draw instead of the engine. Each has one owner. */
	enum class ViewRoot : std::uint8_t
	{
		LodLandAndObjects,
		LodTrees,
		Count,
	};
	inline constexpr std::uint32_t ViewRootBit(ViewRoot a_root) { return 1u << static_cast<std::uint32_t>(a_root); }

	class ViewRootFrame;

	struct ViewRootContribution
	{
		ViewRoot root = ViewRoot::Count;
		bool (*owned)(const ViewRootFrame& a_frame) = nullptr;
	};

	class CullHiddenNodes;

	enum class CullHiddenBit : std::uint8_t
	{
		AsNow,
		Hidden,
	};

	/** @brief Nodes whose hidden bit the engine toggles around the views. Membership reads the bit the views will see, not the live one. */
	struct CullHiddenSource
	{
		CullHiddenBit bit = CullHiddenBit::AsNow;
		void (*nodes)(CullHiddenNodes& a_nodes) = nullptr;
	};
}
