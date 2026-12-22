#pragma once

// Tree wind's scene resources. Included by the feature's sources that use them.

#include "SceneRenderer/Render/Payload/Versioned.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"

#include "RenderGraph/ComputeProgram.h"
#include "Snapshot/Presented.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <Resources/Buffers/Buffer.h>

#include <array>
#include <cstdint>
#include <memory>

namespace SceneRenderer::Draws
{
	struct SceneBuffers;
}
namespace SceneRenderer::Api
{
	class CommitContext;
}

namespace DCLF::Features::TreeWind
{
	/**
	 * @brief The trees' GPU state. Made once at setup, used on the render thread.
	 * Without the program, the wind rows still exist and stay zero at t124, and the pass stays out of the graph.
	 */
	struct TreeWindScene
	{
		// Tree rows (the commits' uploads) and GPU-only clocks, by tree slot.
		Draws::Versioned trees, treeClocks;
		std::shared_ptr<org::Buffer> treeFrameBuffer;  // TreeWindFrameRow
		// One wind buffer per render parity (FrameView::RenderSerial). The Z-prepass writes this render's and the draws read the other.
		// A version TreeWindCS has not written yet (a growth's, zero-filled) is read through the version it last wrote for the parity
		// (WindReadCarry), so a growth does not drop the trees to their listing's wind for a frame.
		std::array<Draws::Versioned, 2> treeWindRows;
		/** @brief The wind buffer render a_render's draws read, which the render before wrote. */
		const Draws::Versioned& WindReadBuffer(std::uint64_t a_render) const { return treeWindRows[(a_render + 1) & 1]; }
		// Render thread. Per parity, the wind version TreeWindCS last wrote, held until it writes the parity again.
		std::array<org::services::NamedEntry, 2> windWritten;
		/**
		 * @brief Render thread. When a_adopted names a version of a_render's read wind that TreeWindCS has not written (a growth's,
		 * zero-filled), the SRV of the version it last wrote for that parity: the wind the render before wrote. Otherwise 0.
		 */
		std::uint32_t WindReadCarry(const Draws::NamedVersions& a_adopted, std::uint64_t a_render) const
		{
			const auto& written = windWritten[(a_render + 1) & 1];
			return written.version && a_adopted.Of(WindReadBuffer(a_render)).serial != written.serial ? written.srvIndex : 0u;
		}
		// Render thread. The clocks version TreeWindCS last stepped trees in. While the adopted one is another (a growth's, whose
		// contents are undefined), it is held as clocksCarry for the render that reads it, and TreeWindCS takes each clock from it.
		org::services::NamedEntry clocksStepped, clocksCarry;
		std::uint64_t clocksCarryRender = ~0ull;
		org::services::FilledContents<> treesFilled;  // the tree rows' content epoch (SceneTables::treesContentEpoch)
		/** @brief The tree rows' content epoch held by the version a_sealed names, ~0 for none. */
		std::uint64_t TreesContentEpoch(const Draws::NamedVersions& a_sealed) const { return treesFilled.Since(a_sealed.Of(trees)).value_or(~0ull); }
		std::uint32_t treeCount = 0;
		std::uint32_t treeFrame = 0;  // the scene frame of treeInputs
		TreeWindFrame treeInputs{};
		// The previous frame's, which wrote the buffer this frame's draws read. ~0u until a frame has run.
		std::uint32_t previousTreeFrame = ~0u;
		TreeWindFrame previousTreeInputs{};
		std::uint64_t previousTreesContentEpoch = ~0ull;  // the tree rows that frame's pass read
		std::uint64_t frameTreesContentEpoch = ~0ull;     // this frame's
		// The wind rows this render's draws read, by what the last render made them from. For Wind.
		struct WindRead
		{
			std::uint64_t render = ~0ull;      // the last render whose rows were written
			TreeWindFrame inputs{};            // what it wrote them from
			std::uint32_t listings = 0;        // the newest listing it had. A tree of a later one has no entry in its rows yet.
			std::uint64_t changes = 1;         // counts the renders whose rows differ from those before
			std::uint64_t fades = 1;           // counts those whose rows would differ without the clocks
			std::uint64_t readChanges = 1;     // of the rows that are read
			std::uint64_t readFades = 1;
			std::uint32_t readListings = 0;
			TreeWindFrame readInputs{};
		} windRead;
		// The tree clocks' seconds: the tickets' frame seconds summed (at each ticket's game time), the ticket last summed, and the
		// seconds the last frame's pass advanced the clocks to. Each frame steps the clocks to the render's game time (SampleTreeWindFrame).
		Snapshot::Presented<double, Snapshot::ClockTraits> clockSeconds;
		double summedSeconds = 0.0, summedTicket = -1.0, drawnSeconds = 0.0;
		bool haveDrawnSeconds = false;
		std::shared_ptr<const ComputeProgram> treeWind;
	};

	/** @brief The trees' GPU state in a_scene, or null before it is made. */
	TreeWindScene* SceneOf(const Draws::SceneBuffers& a_scene);
	/** @brief What sways the trees of a commit's draws, for a pass that moves their vertices itself. */
	struct Wind
	{
		std::uint32_t rows = 0;                                // the wind rows' descriptor (t124's), 0 for none
		float reach = 0.0f;                                    // how far from the eye a tree sways
		const std::vector<std::uint32_t>* objects = nullptr;   // the tree slot, kNodelessTree or kNoTree by object slot
		const std::vector<std::uint32_t>* listings = nullptr;  // the generation by tree slot
		std::uint64_t changes = 0;                             // counts up whenever the rows are others than the last render's
		std::uint64_t fades = 0;                               // likewise for the trees whose clocks stand (StillListings)
		std::uint32_t newestListing = 0;                       // trees of later generations have no entry in the rows yet
		std::array<float, 3> eye{};                            // that the rows' fades are measured from
		float fadeStart = 0.0f;                                // up to there a tree sways in full
	};
	/** @brief The listings of the trees whose clocks nothing advances, by seed row (2 * tree + odd), and 0 for the others. A listing is never still first and advanced later. */
	std::shared_ptr<const std::vector<std::uint32_t>> StillListings();
	/** @brief Render thread, in a commit after the scene's. */
	Wind WindOf(const Api::CommitContext& a_commit);
	/** @brief SceneOf, sharing ownership. */
	std::shared_ptr<TreeWindScene> SharedSceneOf(const Draws::SceneBuffers& a_scene);
}
