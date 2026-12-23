#pragma once

// FrameDriver runs DCLF's render-thread work at each engine point of the frame, from the scene frame's start to Present.
// The feature's hooks call it. It reads the scene through Scene::FrameView and drives IndirectDraws.

#include "SceneRenderer/Api/Views.h"
#include "RenderGraph/Frame/Revision.h"

#include <array>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <ORGModuleServices/Async/PublishedValue.h>

namespace RE
{
	class BSRenderPass;
	class BSShadowLight;
}

namespace SceneRenderer
{
	struct FrameTicket;

	/**
	 * @brief Registers DCLF's scene as a fragment source of the frame revision, like any other client. Main thread, once, before the
	 * render graph initializes. The frame revision takes DCLF's scene at the render owner's Begins, as the source's take allows (it
	 * can skip a Begin), adopts it alone or with the revision it was recorded against, and BeginFrame hands its publication over.
	 */
	void RegisterSceneSource();

	/** @brief Render thread. Whether the engine's utility shader existed at the frame's ticket. False before the first ticket. */
	bool TicketUtilityShader();

	/** @brief A feature's values in the frame ticket: taken of the engine by the game half, read by the render half. */
	enum class TicketPart : std::uint8_t
	{
		WaterScene,  // the tracked water shapes (Features/Water/WaterNative.cpp)
		SkyRoot,     // the sky root's objects (Features/Sky/SkyNative.cpp)
		Fades,       // the fade update's engine inputs (Features/Fades/FadeState.cpp)
		AnimatedFades,  // the animation job's fade updates (Features/Fades/FadeWriters.cpp)
		FirstPerson,  // the first-person latch and skeleton walk (Features/FirstPerson/FirstPersonView.cpp)
		Portals,      // the main camera's portal programs (Features/Portals/PortalsFeature.cpp)
		Membranes,  // the shader effects' membrane geometry, the world's and first person's (Features/MenuViews/MenuScenesMembranes.cpp)
		Precipitation,   // the rain and snow geometry (Features/Precipitation/PrecipitationNative.cpp)
		TreeLodAtlas,    // the worldspace's tree LOD atlas, held (Features/TreeLod/TreeLodTables.cpp)
		GrassShown,      // there while the engine shows its grass node (Features/Grass/GrassDraws.cpp)
		LocalMap,        // the local map another plugin asked for (Features/MenuViews/MenuScenesLocalMapRender.cpp)
		Count
	};
	inline constexpr std::size_t kTicketParts = static_cast<std::size_t>(TicketPart::Count);

	/** @brief Takes a part's values in the game half, inside its capture scope. Null leaves the part empty. */
	using TicketPartCapture = std::shared_ptr<const void> (*)();

	/**
	 * @brief Folds a superseded ticket's part into the fresh ticket's, for values every game update adds to. Game thread, before the
	 * fresh ticket is published. Either may be null.
	 */
	using TicketPartFold = std::shared_ptr<const void> (*)(const std::shared_ptr<const void>& a_older, const std::shared_ptr<const void>& a_fresh);

	/** @brief At install, before the first frame. One capture per part. Without a fold, a superseded ticket's part is dropped. */
	void RegisterTicketPart(TicketPart a_part, TicketPartCapture a_capture, TicketPartFold a_fold = nullptr);

	/** @brief Render thread: the rendered ticket's part, or null (before the first ticket, or when its capture took nothing). */
	const void* TicketPartOf(TicketPart a_part);
	/** @brief Like TicketPartOf, for a reader that keeps the part past the render (a frame-value producer). */
	std::shared_ptr<const void> TicketPartHeld(TicketPart a_part);

	/** @brief DCLF's scene source, from RegisterSceneSource. */
	RenderGraph::Frame::Revision::FragmentSourceId SceneSource();

	class FrameDriver
	{
	public:
		static FrameDriver& Get();
		/** @brief Start-up: the frame driver's rows in the holder table (Snapshot/Holders.h). */
		static bool RegisterHolders();

		/** @brief Render-thread time in DCLF's frame points since the last report. */
		struct Counters
		{
			struct Timing
			{
				double eventsMs = 0.0;  // Present, plus frame-start requests and captures
				double buildMs = 0.0;
				double buildMaxMs = 0.0;
				double sceneMs = 0.0;  // shadow view points only. Scene passes are timed by the coordinator's pump.
				double sceneMaxMs = 0.0;
				std::uint32_t frames = 0;
			} timing;
		};
		Counters& ReportCounters() { return counters; }

		/** @brief Occlusion map frame counts since the last take. */
		struct OcclusionFrames
		{
			// Per occlusion view: maps left empty because the shadow epoch did not draw them, and frames DCLF drew a map while some
			// occluder was not yet a member.
			std::array<std::uint32_t, 2> empty{};
			std::array<std::uint32_t, 2> joining{};
			// Per occlusion view, now: members of the map's phase the frame's set lacks.
			std::array<std::uint32_t, 2> lacking{};
		};
		/** @brief Render thread. Returns and resets the occlusion map counts. */
		OcclusionFrames TakeOcclusionFrames();

		/**
		 * @brief Main::Draw's early point (SetupSunAndSky), every world render. Makes the game update's ticket (GameFrameStart), or keeps
		 * the snapshot's on a repeated render, then runs the render half (BeginFrame) from it.
		 */
		void SceneFrameStart();
		/**
		 * @brief Native, game thread: a routed update's game half (Native::Scene::PrepareRouted, at the SetupSunAndSky point). Takes DCLF's
		 * newest posted scene fragment into a new ticket and installs its claims (none new: the publication the render side adopted
		 * last). The render half renders the ticket later (SceneRenderStart).
		 */
		void SceneGameStart();
		/** @brief Game thread: the ticket the last game half made, null before the first. */
		const std::shared_ptr<const FrameTicket>& GameTicket() const { return gameTicket; }
		/**
		 * @brief Render owner, before the render's Renderer::Begin: the ticket this render renders. At its first render the Begin's frame
		 * revision adopts the ticket's scene fragment, and nothing else of DCLF's scene; a repeat takes nothing.
		 */
		void ExpectTicket(std::shared_ptr<const FrameTicket> a_ticket);
		/** @brief Render owner: a routed render's frame start, the render half (BeginFrame) of the ticket ExpectTicket named. */
		void SceneRenderStart();
		/** @brief Native, main thread: a game update the cadence renders no frame for. Its ticket retires unused when the next is made. */
		void UnrenderedUpdate(std::uint64_t a_snapshot);
		/** @brief The scene source's take at a Begin (Revision::FragmentSource::take). Render owner. */
		RenderGraph::Frame::Revision::FragmentTake TakeAtBegin(std::optional<RenderGraph::Frame::Revision::Fragment>& a_given);
		/** @brief Inside the adoption point: the publication the frame revision has adopted after it. */
		void NoteAdopted(std::shared_ptr<const void> a_publication);
		/** @brief Inside the adoption point: a revision left DCLF's scene, so no coverage counts until a render decides it again. */
		void NoteStoppedDrawing();
		/** @brief Where the claims' installation gate stands (drawing, the last coverage, the stops), for the load hold's stall line. */
		std::string DescribeClaimsGate() const;
		/** @brief Render thread. The ticket the frame renders, null before the first. */
		const FrameTicket* Ticket() const { return ticket.get(); }
		/**
		 * @brief The tickets made, those no render took, those a repeated render made again, and renders whose ticket's scene was not the
		 * one the frame revision had adopted (they draw no DCLF work), scenes a superseded ticket handed on, and scenes a ticket that
		 * retired without handing its scene put back in the post (returned) or let go for a newer one (released), since the last take.
		 */
		struct TicketCounts
		{
			std::uint64_t made = 0, unrendered = 0, remade = 0, unpaired = 0, carried = 0, returned = 0, released = 0;
		};
		TicketCounts TakeTicketCounts();
		/**
		 * @brief Native, game thread, at a publish: a_old's snapshot was never rendered (the cadence dropped it, or a newer publish
		 * replaced it before a render took it). Its scene fragment goes to a_fresh when a_fresh took none.
		 */
		void TicketSuperseded(const FrameTicket& a_old, const FrameTicket& a_fresh);
		/**
		 * @brief Main thread, when the world ends (the main menu opens after a game was loaded). Lets go of DCLF's last world scene.
		 * Until the next world frame nothing replaces it, so without this the publication, its tables' geometry leases and the engine
		 * references handed back since would keep the whole world in memory. Holders::End runs the World rows' game-side ends here; the
		 * render side runs its own at its next frame end that draws no world, the scene lane at its next pass.
		 */
		void LeaveWorld();
		// The newest tickets with an installed frame, which the render side drops once the world ended.
		std::mutex recentTicketsMutex;
		std::array<std::weak_ptr<const FrameTicket>, 8> recentTickets, leftTickets;  // leftTickets: the world's, taken when it ended
		std::size_t recentTicketNext = 0;
		/** @brief Any thread. True from LeaveWorld until the next world update makes a ticket. */
		static bool OutOfWorld();
		/**
		 * @brief Render side, the cull frame's World end (Holders::EndOrder::CullFrame): the newest cull frame, the frame values' view
		 * batches, the CPU frame state and the draw families' recent owners, which keep the world's draws and tables.
		 */
		static void EndCullFrame();
		/** @brief Any thread: counts a_fragment as taken and lets it go through the frame lane, as a scene no world frame draws. */
		void PassOver(RenderGraph::Frame::Revision::Fragment&& a_fragment);
		/** @brief Before Present, in menus too. Queues the CPU pipeline's frame signal and the frame values' signal before DXVK presents. */
		void BeforePresent();
		/** @brief After Present, in menus too. Ends the frame and writes its report. */
		void EndFrame();
		/**
		 * @brief Native, game thread: the start of the skeleton driver's game half, every render. From DCLF's frame start to GameHalfEnd
		 * the rest of the game half reads the ticket's frame globals (FrameGlobals::BeginGameHalf).
		 */
		void GameHalfStart();
		/**
		 * @brief Native, main thread: the end of the skeleton driver's game half, every render. The late poses are confirmed here: the
		 * render half changes no scene graph, so the depth commit would see the same nodes.
		 */
		void GameHalfEnd();
		/** @brief Main thread, game side: the end of an update's call of Main::DrawFrame, after its renders (Snapshot::RegisterUpdateEnd). */
		void UpdateEnd();
		/** @brief Game half, after CS's caster selection. Lists the frame's shadow views. */
		void ShadowCastersSelected();
		void BeforeShadowMaps();
		void AfterShadowMaps();
		/** @brief Main::RenderDepth's world-drawn point. Runs the depth commit with the hosted view work inside it. */
		void DepthCommitted();
		void EarlyPrepass();
		void Prepass();
		/**
		 * @brief At the shadow maps, whether this frame's shadow epoch draws the map. One it cannot draw is held during a load's hold,
		 * and else is a tap error that names what is missing.
		 */
		bool OcclusionReady(std::uint32_t a_map);
		/** @brief At the engine's occlusion point, whether the shadow epoch drew the map. One it did not draw is left without occluders. */
		bool OcclusionDrawn(std::uint32_t a_map);
		/** @brief Start of the main pass's opaque batches: captures the main view. */
		void BeforeOpaquePass();
		/** @brief End of the opaque batches. Runs the main view's colour epoch. */
		void AfterOpaquePass();

	private:
		/** @brief Makes the next ticket. The last one retires, unused when no render took it. */
		void MakeTicket(std::uint64_t a_snapshot, bool a_takeScene);
		/**
		 * @brief The game half: everything the frame start reads or writes of the engine, once per game update. a_takeScene: the game half
		 * picks the scene (routed updates, before the render's Begin); else it installs the one the frame revision adopted at this
		 * frame's Begin.
		 */
		std::shared_ptr<const FrameTicket> GameFrameStart(std::uint64_t a_snapshot, bool a_takeScene);
		/** @brief Render owner. Whether this render repeats the snapshot of the ticket it already renders. */
		bool RepeatsTicket() const;
		/** @brief Makes a_ticket the one the render side renders. */
		void RenderTicket(std::shared_ptr<const FrameTicket> a_ticket);
		/** @brief The render half, once per render: reads only the ticket, the snapshot and CS's frame. */
		void BeginFrame();
		/** @brief Runs every view's work at a_point, in slot order. */
		void RunViewWork(Api::ViewPoint a_point);

		Counters counters;
		OcclusionFrames occlusionFrames;    // lacking is read at the take
		std::uint32_t occlusionAsked = 0;   // the maps OcclusionReady was asked for, this frame
		std::uint32_t occlusionWanted = 0;  // until AfterShadowMaps
		std::uint32_t occlusionTaken = 0;   // the maps AfterShadowMaps asked the shadow epoch for, this frame
		std::uint32_t occlusionDrawn = 0;
		std::shared_ptr<const FrameTicket> gameTicket;  // game side: the newest ticket made
		std::shared_ptr<const FrameTicket> ticket;      // render side: the ticket the frame renders
		std::shared_ptr<const FrameTicket> expected;    // render side: the routed render's ticket, from ExpectTicket to its frame start
		// Render side: the publication the frame revision adopted last. The game half installs it when no newer fragment was posted.
		org::async::PublishedValue<const void> renderAdopted;
		// The last render's coverage of DCLF's claims epochs: the render half publishes it, the game half reads the latest (never waits).
		// 1 + the stops the render side had asked (FrameView::StopsAsked) when its last render was covered; 0 when it was not. A render
		// covered before a stop never lets the game half install the claims again after it.
		std::atomic<std::uint64_t> coveredLast{ 0 };
		std::atomic<std::uint64_t> ticketsMade{ 0 }, ticketsUnrendered{ 0 }, ticketsRemade{ 0 }, ticketsUnpaired{ 0 }, ticketScenesCarried{ 0 };
		std::uint32_t latePosesStep = ~0u;  // native, render side: the ticket whose late poses a depth pass used
		// The World rows' ends (Holders::EndOrder), registered with the rows in RegisterHolders.
		static void EndGameTickets();
		static void EndSceneFragment();
		static void EndRenderTickets();
		static void EndWakeScene();
	};
}
