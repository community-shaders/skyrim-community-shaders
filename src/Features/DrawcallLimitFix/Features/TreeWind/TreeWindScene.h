#pragma once

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "SceneRenderer/Render/Payload/Versioned.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include "Snapshot/Presented.h"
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
	/** @brief The trees' GPU state. Render thread, made whole at setup. */
	struct TreeWindScene
	{
		Draws::Versioned treeClocks;
		std::shared_ptr<org::Buffer> treeFrameBuffer;  // TreeWindFrameRow
		// One wind buffer per render parity (FrameView::RenderSerial): the Z-prepass writes this render's, and the draws read the other.
		std::array<Draws::Versioned, 2> treeWindRows;
		/** @brief What render a_render's draws read, which the render before wrote. */
		const Draws::Versioned& WindReadBuffer(std::uint64_t a_render) const { return treeWindRows[(a_render + 1) & 1]; }
		// Per parity, the wind version TreeWindCS last wrote, held until it writes the parity again.
		std::array<org::services::NamedEntry, 2> windWritten;
		/**
		 * @brief The SRV of the wind version last written for the read parity, while a_adopted names one TreeWindCS has not written (a growth's,
		 * zero-filled). Otherwise 0. Without it a growth would drop the trees to their listing's wind for a frame.
		 */
		std::uint32_t WindReadCarry(const Draws::NamedVersions& a_adopted, std::uint64_t a_render) const
		{
			const auto& written = windWritten[(a_render + 1) & 1];
			return written.version && a_adopted.Of(WindReadBuffer(a_render)).serial != written.serial ? written.srvIndex : 0u;
		}
		// The clocks version TreeWindCS last stepped trees in. While the adopted one is another (a growth's), it is held as clocksCarry, and
		// TreeWindCS takes each clock from it.
		org::services::NamedEntry clocksStepped, clocksCarry;
		std::uint64_t clocksCarryRender = ~0ull;
		std::uint32_t treeCount = 0;
		std::uint32_t treeFrame = 0;  // the scene frame of treeInputs
		TreeWindFrame treeInputs{};
		// What the rows this render's draws read were made from. For Wind.
		struct WindRead
		{
			std::uint64_t render = ~0ull;   // the last render whose rows were written
			TreeWindFrame inputs{};         // what it wrote them from
			std::uint32_t listings = 0;     // the newest listing it had. A tree of a later one has no entry in its rows yet.
			std::uint64_t changes = 1;      // counts the renders whose rows differ from those before
			std::uint64_t fades = 1;        // counts those whose rows would differ without the clocks
			std::uint64_t readChanges = 1;  // of the rows that are read
			std::uint64_t readFades = 1;
			std::uint32_t readListings = 0;
			TreeWindFrame readInputs{};
		} windRead;
		// The game updates' summed frame seconds at each ticket's game time, and those the last frame's pass advanced the clocks to.
		Snapshot::Presented<double, Snapshot::ClockTraits> clockSeconds;
		double drawnSeconds = 0.0;
		bool haveDrawnSeconds = false;
		std::shared_ptr<const ComputeProgram> treeWind;
	};

	/** @brief Null before it is made. */
	TreeWindScene* SceneOf(const Draws::SceneBuffers& a_scene);
	/** @brief What sways the trees, for a pass that moves their vertices itself. */
	struct Wind
	{
		std::uint32_t rows = 0;                                // the wind rows' descriptor (t124's), 0 for none
		float reach = 0.0f;                                    // how far from the eye a tree sways
		const std::vector<std::uint32_t>* objects = nullptr;   // the tree slot, kNodelessTree or kNoTree by object slot
		const std::vector<std::uint32_t>* listings = nullptr;  // the generation by tree slot
		std::uint64_t changes = 0;                             // counts up whenever the rows are others than the last render's
		std::uint64_t fades = 0;                               // likewise for the trees whose clocks stand (ListedTree)
		std::uint32_t newestListing = 0;                       // trees of later generations have no entry in the rows yet
		std::array<float, 3> eye{};                            // that the rows' fades are measured from
		float fadeStart = 0.0f;                                // up to there a tree sways in full
	};
	/** @brief What a listing says of its tree. It stays the same until the slot has another listing. */
	struct ListedTree
	{
		std::uint32_t generation = 0;     // the listing, 0 for none yet
		bool clockStands = false;         // nothing advances its clock
		std::array<float, 3> position{};  // the node's, which the rows' fade is measured to
		bool operator==(const ListedTree&) const = default;
	};
	/** @brief Any thread. By tree slot. Null before the first listing. */
	std::shared_ptr<const std::vector<ListedTree>> ListedTrees();
	/** @brief Render thread, in a commit after the scene's. */
	Wind WindOf(const Api::CommitContext& a_commit);
	/** @brief The tree clock inputs as the ticket being read took them (FrameGlobals::Current), zero before install. */
	TreeWindFrame TicketWindFrame();
	std::shared_ptr<TreeWindScene> SharedSceneOf(const Draws::SceneBuffers& a_scene);
}
