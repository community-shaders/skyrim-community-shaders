#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <ORGModuleServices/Async/PublishedValue.h>
#include <ankerl/unordered_dense.h>

#include "Features/DrawcallLimitFix/Features/Portals/PortalContext.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalGraph.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalWalk.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF
{
	/**
	 * @brief The game half's portal walks (PortalWalk) on a copy of the engine's graph: the main camera's, right after Main::Update's, and the
	 * candidate shadow lights'. What they reached answers the engine's questions, and their contexts carry it to the render side. Writes no
	 * engine object and reads nothing the engine's culls wrote.
	 */
	class PortalViews
	{
	public:
		static PortalViews& Get();

		/** @brief Any thread, after it: a portal graph was destroyed, so a graph at the same address from now on is another one. */
		void NoteGraphEnded() { graphsEnded.fetch_add(1, std::memory_order_release); }

		/** @brief Copies the graph and walks it at the game camera. Game thread, after Main::Update's walk. */
		void Build();
		/** @brief Whether the last Build had a graph to walk. Game thread. */
		bool Walked() const { return valid; }
		/**
		 * @brief The room of the last Build's camera, as the engine's walk picks it: a_previous while it still holds the near-plane centre, else
		 * the graph's first room holding it, else null. Game thread, after Build.
		 */
		const void* CameraRoom(const void* a_previous) const;
		/** @brief Game thread. Independent of the walk's scratch. */
		Portals::ContextHold MainContext() const
		{
			NoteWalkRead();
			return mainContext;
		}
		/** @brief PortalModel::Visible with its reason as text: 1 in view, 0 culled, -1 no program. */
		static int Visible(std::span<const std::uint32_t> a_words, std::uint32_t a_program, const float a_centre[3], float a_radius, std::uint32_t a_nodeFlags,
			std::string& a_why);
		/**
		 * @brief The main walk the caller's frame reads: on the render side its ticket's, since the game thread's next walk rewrites this object
		 * meanwhile, else the last walk's, for the game half on the walk's own thread. Null before the first.
		 */
		const Portals::Context* FrameContext() const;
		/**
		 * @brief The program each of a_nodes is culled through, from its nearest room or portal shared node: 1 + a room's index, a shared node's own,
		 * the always-render program for a parentless always-render child, else 0 for unbound space. kPortalNoProgram for a node with no record.
		 * FrameContext's. The chains come from one version of the scene family's records.
		 */
		void ProgramsOf(std::span<const void* const> a_nodes, std::span<std::uint32_t> a_out) const;
		/** @brief 1 + the room's index in FrameContext's graph, else kPortalNoProgram. The same threads as FrameContext. */
		std::uint32_t ProgramOfRoom(const void* a_room) const;
		/** @brief Changes whenever ProgramsOf's or Portals::ChainOf's answers may have. Read it before them, so that they are never older than it. */
		std::uint64_t ProgramsVersion() const;
		/**
		 * @brief Main::IsRoomVisible (AE 36618) for the main view, from the newest walk: true for a null node and for one that is no room or portal
		 * shared node, as the engine's. None before the first walk. Any thread.
		 */
		std::optional<bool> RoomVisible(const void* a_node) const;

		/** @brief A shadow light's rooms as its portal-graph entry holds them (AE 106342, AE 106400). */
		struct LightRooms
		{
			bool visibleUnbound = true;      // +0x130
			std::vector<const void*> rooms;  // multiBoundRoomAccumList (+0x18)
			std::uint32_t walk = 0;          // how the last call left it: LightWalk
			// The largest radius the light has had. With the current one a flickering light would cross a portal again and again, and the room
			// behind it would leave its shadow map and come back.
			float reach = 0.0f;
			const void* room = nullptr;   // where the last walk started (+0x30): a key, only looked up
			std::uint64_t roomGraph = 0;  // room's graph, as PortalViews::graphSerial
			Portals::ContextHold context;
		};
		enum LightWalk : std::uint32_t
		{
			kLightUntouched,  // not walked this frame (hidden, faded, on an object node): the engine keeps its last entry
			kLightBounds,
			kLightWalked,
			kLightNoGraph,  // no portal graph with rooms: nothing for a strict light's walk to reach, nor to gate
		};
		/** @brief AE 106342 for one light. Game thread, after Build. */
		void WalkLight(const void* a_light, LightRooms& a_rooms);
		/** @brief The last walked light is kept, so its edge flags become the shapes'. The engine walks only kept lights. */
		void CommitLightWalk();
		/** @brief AE 76121: the light and the world camera both see unbound space, or share a room. */
		bool SharesRoom(const LightRooms& a_light) const;

	private:
		PortalViews() = default;

		/** @brief Takes a new copy of the graph and brings the room, shared node and always-render indexes up to it. */
		void Index(std::shared_ptr<const Portals::GraphCopy> a_next, bool a_newGraph);
		/** @brief Makes the main walk's context and publishes it. */
		void PublishContext();
		/** @brief Logs, once, a read of the walk's own state from another thread than the walk's, whose next walk rewrites it. */
		void NoteWalkRead() const;
		std::atomic<std::thread::id> walkThread{};  // Build's thread

		// The main walk, then the lights' in turn, which go on from its shape scratch.
		PortalWalk walk;
		std::shared_ptr<const Portals::GraphCopy> graph;  // the last copy, kept while there is no graph
		bool valid = false;                               // the last Build walked it
		std::uint64_t graphEnded = 0;                     // graphsEnded when Build took graph
		std::atomic<std::uint64_t> graphsEnded{ 0 };      // NoteGraphEnded
		std::uint64_t graphSerial = 0;                    // counts the graphs Build found, since a new one can have a freed one's address
		// The shapes' edge flags, which persist across walks: the main walks' and the kept lights'.
		PortalWalk::EdgeFlags edgeFlags;
		bool lightFlagsPending = false;  // walk has the last light's
		// What the main walk reached.
		bool mainUnbound = false;
		std::vector<const void*> mainRooms;  // the rooms it popped
		const void* mainCameraRoom = nullptr;
		std::array<float, 3> nearPoint{};

		// For the contexts.
		std::shared_ptr<const Portals::RoomIndex> roomIndex;       // room -> index
		std::shared_ptr<const Portals::RoomIndex> sharedPrograms;  // shared node -> program
		std::shared_ptr<const ankerl::unordered_dense::set<const void*>> alwaysRender;
		std::uint64_t graphVersion = 0;  // bumped when program numbers or ProgramsOf's answers move
		std::uint64_t contextGeneration = 0;
		Portals::ContextHold mainContext;                              // Build's thread
		org::async::PublishedValue<const Portals::Context> published;  // mainContext, for RoomVisible's threads
	};
}
