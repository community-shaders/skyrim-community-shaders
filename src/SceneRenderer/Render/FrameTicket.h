#pragma once

#include "RenderGraph/Frame/Revision.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Snapshot/Holders.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace SceneRenderer
{
	struct FrameGlobals;
	namespace LatePoses
	{
		struct FramePlan;
	}

	/**
	 * @brief Everything DCLF's frame start takes of the engine (FrameDriver::GameFrameStart), once per game update on the game thread. The
	 * render half reads only the ticket, the snapshot and CS's frame. A repeated snapshot renders its ticket again. A ticket no render took
	 * retires unused, but its frame values are still sampled, so the next render's upload sends them.
	 *
	 * Immutable once published except for the mutable members, which hand ownership between the two sides.
	 */
	struct FrameTicket
	{
		FrameTicket() = default;
		// A scene no render was handed goes back to the post (FrameDriver.cpp).
		~FrameTicket();
		FrameTicket(const FrameTicket&) = delete;
		FrameTicket& operator=(const FrameTicket&) = delete;

		std::uint32_t sceneStep = 0;    // a repeated render moves on
		std::uint64_t publication = 0;  // the installed publication's sequence, 0 for none
		std::uint64_t world = 0;        // Snapshot::Holders::WorldStamp
		bool utilityShader = false;     // the engine's exists
		std::shared_ptr<const FrameGlobals> globals;
		std::shared_ptr<const LatePoses::FramePlan> latePlan;  // every render of the ticket uses it
		std::uint64_t valuesSample = 0;                        // the newest frame values sampling job at its game half. Its renders upload no later rows
		// The features' values (RegisterTicketPart). Written by the game thread before the publish.
		mutable std::array<std::shared_ptr<const void>, kTicketParts> parts;
		// The scene fragment the game half took out of the post. The ticket's first render hands it to the frame revision
		// (FrameDriver::ExpectTicket). Render side only.
		mutable std::optional<RenderGraph::Frame::Revision::Fragment> scene;
		mutable std::atomic<bool> rendered{ false };  // a render took the ticket
		// No render will take the ticket. The next ticket made folds its parts in.
		mutable std::atomic<bool> partsLeft{ false };
		// Whichever side exchanges it first owns `scene`.
		mutable std::atomic<bool> sceneHanded{ false };
		// LatePoses::ConfirmFrame. Written once, before the publish.
		mutable bool latePosesConfirmed = false;
		// What the game half installed, which its renders adopt. The render side drops it once the world ended, since a parked render thread
		// keeps the world's last ticket through the menu.
		mutable Scene::FrameView::HeldInstalledFrame<"frame ticket"> installed;
		::Snapshot::Holders::Live<FrameTicket> live;  // the holder table's DCLF.FrameTickets row
	};
}
