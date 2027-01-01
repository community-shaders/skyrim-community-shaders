#pragma once

// Runs DCLF's work at each engine point of the frame: the game half on the game thread, the rest on the render thread.

#include "RenderGraph/Frame/Revision.h"
#include "SceneRenderer/Api/Views.h"
#include "Snapshot/Events.h"

#include <ORGModuleServices/Async/PublishedValue.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

namespace SceneRenderer
{
	struct FrameTicket;

	namespace LatePoses
	{
		struct FramePlan;
	}

	inline double MillisecondsSince(std::chrono::steady_clock::time_point a_start)
	{
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a_start).count();
	}

	/** @brief Registers DCLF's scene as a fragment source of the frame revision. Main thread, once, before the render graph initializes. */
	void RegisterSceneSource();

	/** @brief Render thread. Whether the engine's utility shader existed at the frame's ticket. False before the first ticket. */
	bool TicketUtilityShader();

	/** @brief A feature's values in the frame ticket: taken of the engine by the game half, read by the render half. */
	enum class TicketPart : std::uint8_t
	{
		WaterScene,     // the tracked water shapes (Features/Water/WaterNative.cpp)
		SkyRoot,        // the sky root's objects (Features/Sky/SkyNative.cpp)
		Fades,          // the fade update's engine inputs (Features/Fades/FadeState.cpp)
		AnimatedFades,  // the animation job's fade updates (Features/Fades/FadeWriters.cpp)
		FirstPerson,    // the first-person latch and skeleton walk (Features/FirstPerson/FirstPersonView.cpp)
		Portals,        // the main camera's portal programs (Features/Portals/PortalsFeature.cpp)
		Membranes,      // the shader effects' membrane geometry, the world's and first person's (Features/MenuViews/MenuScenesMembranes.cpp)
		Precipitation,  // the rain and snow geometry (Features/Precipitation/PrecipitationNative.cpp)
		TreeLodAtlas,   // the worldspace's tree LOD atlas, held (Features/TreeLod/TreeLodTables.cpp)
		LocalMap,       // the local map another plugin asked for (Features/MenuViews/MenuScenesLocalMapRender.cpp)
		Count
	};
	inline constexpr std::size_t kTicketParts = static_cast<std::size_t>(TicketPart::Count);

	/** @brief Takes a part's values in the game half, inside its capture scope. Null leaves the part empty. */
	using TicketPartCapture = std::shared_ptr<const void> (*)();

	/** @brief Folds a superseded ticket's part into the fresh one's, for values every update adds to. Game thread. Either may be null. */
	using TicketPartFold = std::shared_ptr<const void> (*)(const std::shared_ptr<const void>& a_older, const std::shared_ptr<const void>& a_fresh);

	/** @brief At install, before the first frame. One capture per part. Without a fold, a superseded ticket's part is dropped. */
	void RegisterTicketPart(TicketPart a_part, TicketPartCapture a_capture, TicketPartFold a_fold = nullptr);

	/** @brief Render thread: the rendered ticket's part, or null. The game half must not call it beside a render, which replaces the ticket. */
	const void* TicketPartOf(TicketPart a_part);
	/** @brief Like TicketPartOf, for a reader that keeps the part past the render (a frame-value producer). */
	std::shared_ptr<const void> TicketPartHeld(TicketPart a_part);

	/**
	 * @brief DCLF's points of a frame. A game update makes one ticket. The render side draws it once, more than once (a repeated
	 * snapshot) or not at all, and neither side waits for the other.
	 *
	 * Game thread: GameHalfStart, SceneGameStart makes the ticket, GameHalfEnd confirms its late poses, and the snapshot's publish hands it
	 * over. Render thread, for each render: ExpectTicket, SceneAtBegin, SceneRenderStart, the draw points (BeforeShadowMaps to
	 * AfterOpaquePass), EndFrame. A frame drawn on the main thread runs both halves in SceneFrameStart, after its Begin.
	 *
	 * The first render of a ticket takes its scene fragment, and a repeat takes nothing. A ticket no render took hands its fragment and
	 * its additive parts to the newer one (TicketSuperseded). With no newer one, the fragment goes back to the post with the ticket, and
	 * the next ticket made folds the parts in (FrameTicket::partsLeft).
	 */
	class FrameDriver
	{
	public:
		static FrameDriver& Get();
		/** @brief Start-up: registers the frame driver's rows in the holder table (Snapshot/Holders.h). */
		static bool RegisterHolders();

		/** @brief Render thread: the time in DCLF's frame points from the last Present but one to the last, in microseconds. */
		double LastFrameUs() const { return lastFrameUs; }

		/** @brief Main::Draw's early point (SetupSunAndSky) when the main thread draws the world, for a menu's frozen background. Runs both halves. */
		void SceneFrameStart();
		/**
		 * @brief Game thread: a routed update's game half, at the SetupSunAndSky point. Takes the newest posted scene fragment into a new
		 * ticket and installs its claims, or those of the publication the render side adopted last.
		 */
		void SceneGameStart();
		/** @brief Game thread: the ticket the last game half made, or null. */
		const std::shared_ptr<const FrameTicket>& GameTicket() const { return gameTicket; }
		/** @brief Render owner, before the render's Renderer::Begin: the ticket this render draws. */
		void ExpectTicket(std::shared_ptr<const FrameTicket> a_ticket);
		/** @brief Render owner: the render half of the ticket ExpectTicket named. */
		void SceneRenderStart();
		/** @brief The scene this Begin gets (Revision::FragmentSource::atBegin). Render owner. */
		RenderGraph::Frame::Revision::FragmentOffer SceneAtBegin();
		/** @brief Inside the adoption point: the publication the frame revision has now adopted. */
		void NoteAdopted(std::shared_ptr<const void> a_publication);
		/** @brief Inside the adoption point: a revision left DCLF's scene, so no coverage counts until a render decides it again. */
		void NoteStoppedDrawing();
		/** @brief The state of the claims' installation gate, for the load hold's stall line. */
		std::string DescribeClaimsGate() const;
		/** @brief Render thread. The ticket the frame renders, or null. */
		const FrameTicket* Ticket() const { return ticket.get(); }
		/**
		 * @brief Game thread, at a publish: a_old's snapshot was never rendered. Its fragment goes to a_fresh when that took none, and its
		 * parts fold into it. a_fresh is null when the newer snapshot has no ticket (a frozen-background menu, a loading screen, a movie).
		 */
		void TicketSuperseded(const FrameTicket& a_old, const FrameTicket* a_fresh);
		/**
		 * @brief Main thread, when a loading screen starts or the main menu opens. Lets go of DCLF's last world scene, which would otherwise
		 * keep the whole world in memory. Runs the World rows' game-side ends (Holders::EndWorld). The render side runs its own at its next frame
		 * end that draws no world, the scene lane at its next pass.
		 */
		void LeaveWorld();
		/** @brief Any thread. True from LeaveWorld until the next world update makes a ticket. */
		static bool OutOfWorld();
		/** @brief Render side, at the world's end (EndOrder::CullFrame): drops the cull frame, view batches, CPU frame state and recent owners. */
		static void EndCullFrame();
		/** @brief Any thread: counts a_fragment as taken and drops it through the frame lane, as no world frame draws it. */
		void PassOver(RenderGraph::Frame::Revision::Fragment&& a_fragment);
		/** @brief After Present, in menus too. Ends the frame and writes its report. */
		void EndFrame();
		/** @brief Game thread, at each update's capture: its events. A camera cut, teleport or load is kept until the next ticket. */
		void NoteUpdate(const ::Snapshot::Events& a_events);
		/** @brief Game thread, every render: the start of the game half, which reads the ticket's frame globals until GameHalfEnd. */
		void GameHalfStart();
		/** @brief Main thread, every render. Confirms the late poses here, since the render half changes no scene graph. */
		void GameHalfEnd();
		void BeforeShadowMaps();
		void AfterShadowMaps();
		/** @brief Main::RenderDepth's world-drawn point. Runs the depth commit with the hosted view work inside it. */
		void DepthCommitted();
		void EarlyPrepass();
		void Prepass();
		/** @brief At the shadow maps, whether the shadow epoch draws the map. If not, a load's hold waits for it, or else it is a tap error. */
		bool OcclusionReady(std::uint32_t a_map);
		/** @brief At the engine's occlusion point, whether the shadow epoch drew the map. */
		bool OcclusionDrawn(std::uint32_t a_map) const;
		void BeforeOpaquePass();
		void AfterOpaquePass();

	private:
		/** @brief Adds a frame point's time to the frame's total. No point runs inside another. */
		class TimedPoint
		{
		public:
			explicit TimedPoint(double& a_totalUs) :
				totalUs(a_totalUs) {}
			~TimedPoint() { totalUs += 1000.0 * MillisecondsSince(start); }
			TimedPoint(const TimedPoint&) = delete;
			TimedPoint& operator=(const TimedPoint&) = delete;

		private:
			double& totalUs;
			std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		};
		/** @brief Which scene a ticket's game half installs. */
		enum class TicketScene : std::uint8_t
		{
			Adopted,  // the one the frame revision adopted at this frame's Begin
			Taken,    // the newest posted one, taken by the game half before the render's Begin (routed updates)
		};
		/** @brief Makes the next ticket and retires the last one. */
		void MakeTicket(TicketScene a_scene);
		/** @brief The game half: everything the frame start reads or writes of the engine, once per game update. */
		std::shared_ptr<const FrameTicket> GameFrameStart(TicketScene a_scene);
		/** @brief Render owner, before a_ticket's render: runs the ends of a world that no frame without a world followed. */
		static void EndWorldBefore(const FrameTicket& a_ticket);
		void RenderTicket(std::shared_ptr<const FrameTicket> a_ticket);
		/** @brief The render half, once per render. Reads only the ticket, the snapshot and CS's frame. */
		void BeginFrame();
		/** @brief Runs every view's work at a_point, in slot order. */
		void RunViewWork(Api::ViewPoint a_point);

		double frameUs = 0.0, lastFrameUs = 0.0;
		std::uint32_t occlusionWanted = 0;  // the maps the shadow epoch must draw, until AfterShadowMaps
		std::uint32_t occlusionDrawn = 0;
		std::shared_ptr<const FrameTicket> gameTicket;  // game side
		bool cutSeen = false;                           // game side: since the last ticket the camera moved further than the visibility readback follows
		std::shared_ptr<const FrameTicket> ticket;      // render side
		// Render side: the late poses the render's frame values were kicked with. On one thread the kick comes before the confirmation.
		std::shared_ptr<const LatePoses::FramePlan> latePlanKicked;
		std::shared_ptr<const FrameTicket> expected;  // render side: from ExpectTicket to the routed render's frame start
		// Render side: the publication the frame revision adopted last. The game half installs it when no newer fragment was posted.
		org::async::PublishedValue<const void> renderAdopted;
		// Render half to game half: 1 + the stops asked (FrameView::StopsAsked) when the last render's claims epochs were covered, else 0. A
		// render covered before a stop thus never lets the game half install the claims again after it.
		std::atomic<std::uint64_t> coveredLast{ 0 };
		// A world's last few tickets, which the snapshots of a parked render thread may still hold.
		static constexpr std::size_t kRecentTickets = 8;
		using RecentTickets = std::array<std::weak_ptr<const FrameTicket>, kRecentTickets>;
		// The game thread adds a ticket per update, and the render side takes the list once per world. Held for one copy or swap only.
		std::mutex recentTicketsMutex;
		RecentTickets recentTickets, leftTickets;  // leftTickets: the world's, taken when it ended
		std::size_t recentTicketNext = 0;
		// The World rows' ends (Holders::EndOrder), registered with the rows in RegisterHolders.
		static void EndGameTickets();
		static void EndSceneFragment();
		static void EndRenderTickets();
		static void EndWakeScene();
	};
}
