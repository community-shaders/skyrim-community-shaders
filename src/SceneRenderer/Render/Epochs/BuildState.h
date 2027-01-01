#pragma once

// What DCLF's epoch graphs are built from, as one immutable value. The render thread posts a new one with the revision inputs when its
// live state changes. Builds run on the scene worker meanwhile, so they read only this value. Once every build of it is staged, snapshots
// are made for it, and it becomes the attached one at the Begin that adopts such a snapshot.
//
// Per-frame fields stay on the live resources. A pass takes its conditions from the state it was made with, not from the attached
// graphs. Self-contained, since features include it.

#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Epochs/ViewEpoch.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Shadow/ShadowFrame.h"

#include <ORGModuleServices/BuildInputs.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace SceneRenderer::Draws
{
	/** @brief The shadow view slots' buffers and shadow maps as the render thread last made them, which a shadow build declares. */
	struct ShadowSlotBuffers
	{
		std::vector<Versioned> drawArgs, bucketCounts;
		std::vector<std::uint32_t> drawArgsOwner;
		std::vector<std::shared_ptr<org::Buffer>> count;
		std::array<FrameAnchors::Texture, kShadowDepthTargets> depth{};
		std::array<std::uint32_t, kShadowDepthTargets> depthLayers{};

		/** @brief Whether this slot declares its arguments, since a pass declares each shared buffer once. */
		bool OwnsDrawArgs(std::size_t a_slot) const { return a_slot >= drawArgsOwner.size() || drawArgsOwner[a_slot] == a_slot; }
	};

	// Render thread.
	ShadowSlotBuffers MakeShadowSlotBuffers(const ShadowResources& a_shadow);
	bool SameShadowSlotBuffers(const ShadowSlotBuffers& a_slots, const ShadowResources& a_shadow);

	struct ViewBuild
	{
		std::shared_ptr<ViewResources> resources;
		std::shared_ptr<Resources> main;
		FrameAnchors::Texture target;
		std::shared_ptr<org::PixelBuffer> depth;
		std::shared_ptr<const std::vector<FrameBuffer>> frameBuffers;  // null without its own frame constants
		std::uint32_t width = 0, height = 0;

		bool operator==(const ViewBuild&) const = default;
	};

	struct BuildState
	{
		// A snapshot is made only for the built value or an older one.
		std::uint64_t serial = 0;
		GraphConditions conditions;
		std::shared_ptr<Resources> main;
		// The views drawing from the main resources.
		std::array<std::shared_ptr<ViewResources>, Api::kMaxViewSets> mainViews{};
		std::array<ViewBuild, kViews> views{};
		std::shared_ptr<ShadowResources> shadow;
		std::shared_ptr<const ShadowSlotBuffers> shadowSlots;
		std::vector<std::shared_ptr<const void>> passStates;

		/** @brief Empty for a view not made. */
		const ViewBuild& View(ViewKind a_kind) const { return views[a_kind.index]; }
		/** @brief The part whose resources are a_view, or null. */
		const ViewBuild* ViewOf(const ViewResources* a_view) const;
	};

	/**
	 * @brief Inside a graph build, the state the build manager handed it out with. The extension holds it for the build. Outside a build
	 * null, with a warning that names a_who.
	 */
	std::shared_ptr<const BuildState> BuildingState(const char* a_who);

	/** @brief The serials of the built and the attached state. */
	using BuildStates = org::services::BuildInputs<BuildState>;
	BuildStates& BuildStateInputs();

	/** @brief Render thread, when a snapshot made for a_state is adopted. Its conditions become the attached conditions. */
	void PublishAttachedBuildState(std::shared_ptr<const BuildState> a_state);
	// Any thread. 0 before the first.
	std::uint64_t AttachedBuildSerial();
	std::uint64_t BuiltBuildSerial();
}
