#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <ORGModuleServices/Async/PublishedValue.h>
#include <ankerl/unordered_dense.h>

#include "SceneRenderer/Observe/ReportSchedule.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalContext.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalGraph.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace RE
{
	class NiAVObject;
	class NiNode;
}

namespace SceneRenderer
{
	namespace Api
	{
		class RootProgramsJudge;
	}
}

namespace DCLF
{
	/**
	 * @brief A port of the engine's portal and occluder walk for the main camera (FUN_1401a43c0, Traverse FUN_1414a41e0).
	 * Builds one compound-frustum program per visible room and one for unbound space, using DCLF's own copy of the shape scratch.
	 * The main walk also builds each portal shared node's (BuildShared) and numbers them after the rooms'.
	 * It writes no engine object and reads nothing the engine's culls wrote. Render thread, right after Main::Update's walk.
	 */
	class PortalViews
	{
	public:
		using PlaneSet = PortalModel::PlaneSet;
		using Op = PortalModel::Op;
		using Program = PortalModel::Program;

		struct Frame
		{
			std::uint32_t sceneFrame = ~0u;
			const void* graph = nullptr;  // the ShadowSceneNode's portal graph (+0x228); null: nothing built
			bool valid = false;
			bool visibleUnbound = false;           // a walk reached unbound space
			Program unbound;                       // the portal-graph entry's own (+0x68): unbound space
			std::vector<const void*> roomKeys;     // the visibility map's rooms, as inserted
			std::vector<Program> rooms;            // by roomKeys
			std::vector<const void*> accumulated;  // rooms the walk popped (multiBoundRoomAccumList), in order
			const void* cameraRoom = nullptr;      // first room holding the camera's near-plane centre
			// The main walk's portal shared nodes, by sharedNodes' order: each one's frustum, and whether the engine culls into it
			// (a portal of a popped room). Empty in a light's walk.
			std::vector<Program> shared;
			std::vector<std::uint8_t> sharedReached;
		};

		static PortalViews& Get();

		/** @brief Any thread, after its write: a portal graph's rooms or always-render children changed. The next Build reads them again. */
		void NoteGraphLists() { graphListWrites.fetch_add(1, std::memory_order_release); }
		/** @brief Any thread, after it: a portal graph was destroyed. A graph at the same address from now on is another one. */
		void NoteGraphEnded()
		{
			graphsEnded.fetch_add(1, std::memory_order_release);
			NoteGraphLists();
		}

		/** @brief Builds this frame's programs. Render thread, after Main::Update's walk. */
		void Build();
		/** @brief A walker of graph copies (WalkCopy), with its own walk state. */
		static std::unique_ptr<PortalViews> Walker();
		/**
		 * @brief The main walk on a_context's graph copy from a camera's bytes (an NiCamera's rotation, eye, world-to-camera, frustum and
		 * viewport at their offsets), encoded in a_context's numbering with the camera's view planes as the header. It starts from the
		 * edge flags the copy holds, so a walk depends only on the copy and the camera. False without a copy. A walker's, any thread.
		 */
		bool WalkCopy(const Portals::Context& a_context, const std::byte* a_camera, std::vector<std::uint32_t>& a_words);
		/**
		 * @brief Native's game half, when it takes its scene step: the main walk and its context carry that step. Build ran in
		 * Main::Update before the step existed, and the light walks and the light context atlas compare against it.
		 */
		void StampMainStep(std::uint32_t a_step);
		const Frame& Current() const { return frame; }
		/** @brief a_room's program this frame, or null when the room was not reached. */
		const Program* RoomProgram(const void* a_room) const;
		/**
		 * @brief Encodes this frame's programs as FadeStateCS and BuildDraws read them (PortalPrograms.h). a_main adds the main walk's
		 * shared node programs and the always-render program after the rooms'. a_header is the view planes the words carry.
		 */
		void Encode(std::vector<std::uint32_t>& a_words, bool a_main, const PlaneSet& a_header) const;
		/** @brief Owned main-view context, independent of mutable walk scratch. Render thread. */
		Portals::ContextHold MainContext() const
		{
			NoteWalkRead();
			return mainContext;
		}
		/**
		 * @brief PortalPrograms.hlsli's PortalTest on the CPU. Returns 1 in view, 0 culled, -1 no program.
		 * a_nodeFlags bits: always-draw 11, preprocessed 12, preprocess-hidden 20.
		 */
		static int Visible(std::span<const std::uint32_t> a_words, std::uint32_t a_program, const float a_centre[3], float a_radius, std::uint32_t a_nodeFlags,
			std::string& a_why);
		/**
		 * @brief The main walk the caller's frame reads. Native's render side: its ticket's (the game thread's next walk rewrites this
		 * object meanwhile). Otherwise the last walk's. Null before the first.
		 */
		const Portals::Context* FrameContext() const;
		/** @brief FrameContext's programs, empty without one. */
		std::span<const std::uint32_t> FramePrograms() const;
		/**
		 * @brief The program a node is culled through, from its nearest room or portal shared node: 1 + a room's index, a shared node's
		 * own program, the always-render program for a parentless always-render child, else 0 for unbound space. FrameContext's.
		 * The chain comes from the scene family's records (Portals::GateFactsOf), so any thread; a node with no record has no program.
		 */
		std::uint32_t ProgramOf(const void* a_node) const;
		/** @brief ProgramOf for each of a_nodes, into a_out (as long), from one version of the scene tree, each chain walked once. */
		void ProgramsOf(std::span<const void* const> a_nodes, std::span<std::uint32_t> a_out) const;
		/** @brief A walked room's program (1 + its room index), else kPortalNoProgram. FrameContext's rooms. */
		std::uint32_t ProgramOfRoom(const void* a_room) const;
		/** @brief Changes whenever ProgramOf's or Portals::ChainOf's answers may have changed. Read it before them, so that they are never older than it. */
		std::uint64_t ProgramsVersion() const;
		/**
		 * @brief After a dump, the first full judge writes a sample of the roots with their chains, the program ProgramOf gave each,
		 * and how the engine's culls would reach each root (Diagnostics/PortalDump.cpp). CS_DCLF_PORTAL_DUMP's go to the log, the
		 * capture's to portals.txt. The judge's thread.
		 */
		void DumpJudgedRoots(const Api::RootProgramsJudge& a_roots);

		/**
		 * @brief The keys Main::IsRoomVisible (0x140649f20) answers for the main view: walked rooms and held portal shared nodes.
		 * Immutable once published.
		 */
		struct VisibleSet
		{
			/** @brief Per graph: its rooms, and each portal's shared node with the portal's two rooms. */
			struct GraphKeys
			{
				const void* graph = nullptr;
				std::uint64_t version = 0;    // graphVersion when it was built: an address and counts can be another graph's
				std::uint64_t signature = 0;  // the room and portal counts it was built from
				ankerl::unordered_dense::set<const void*> rooms;
				ankerl::unordered_dense::map<const void*, std::array<const void*, 2>> shared;  // a null room: unbound space
			};
			struct Keys
			{
				ankerl::unordered_dense::set<const void*> rooms;
				ankerl::unordered_dense::set<const void*> shared;
			};
			enum Kind : std::uint8_t
			{
				kNoKey,  // a null key: true
				kRoom,
				kShared,
				kOther,  // not a room or shared node (or no graph): true, as the engine's
			};
			struct Answer
			{
				bool visible = true;
				Kind kind = kNoKey;
			};

			std::uint64_t generation = 0;
			std::uint32_t sceneFrame = ~0u;
			std::shared_ptr<const GraphKeys> graph;  // null: no walk this frame
			std::uint32_t graphAge = 0;              // publishes since the graph last changed
			Keys current;
			Keys previous;  // the previous set's current (for observers' frame alignment)

			/** @brief Main::IsRoomVisible on keys alone. a_previous reads the previous walk's keys. */
			Answer Visible(const void* a_key, bool a_previous = false) const;
		};

		/**
		 * @brief A lock-free hold on the newest VisibleSet, because MSVC's atomic shared_ptr takes a lock.
		 * Any thread, on the stack only. Not freed while held. Null before the first publish.
		 */
		class VisibleSetHold
		{
		public:
			VisibleSetHold();
			VisibleSetHold(const VisibleSetHold&) = delete;
			VisibleSetHold& operator=(const VisibleSetHold&) = delete;
			const VisibleSet* get() const { return read.get(); }
			const VisibleSet* operator->() const { return read.get(); }
			explicit operator bool() const { return static_cast<bool>(read); }

		private:
			org::async::PublishedValue<const VisibleSet>::Reader read;
		};
		/** @brief From now on Build publishes a VisibleSet every frame. */
		void PublishVisibleSets() { publishVisible.store(true, std::memory_order_release); }

		/**
		 * @brief A shadow light's rooms as its portal-graph entry holds them (port of FUN_1414a2530 / FUN_1414a6400).
		 * The cases are in dclf-architecture.md, "PortalViews::WalkLight". An unwalked light keeps its entry.
		 */
		struct LightRooms
		{
			bool visibleUnbound = true;      // +0x130
			std::vector<const void*> rooms;  // multiBoundRoomAccumList (+0x18)
			std::uint32_t walk = 0;          // how the last call left it: LightWalk
			Portals::ContextHold context;
		};
		enum LightWalk : std::uint32_t
		{
			kLightUntouched,  // not walked this frame (hidden, faded, on an object node): the engine keeps its last entry
			kLightBounds,
			kLightWalked,
			kLightNoGraph,  // no portal graph with rooms: nothing for a strict light's walk to reach, nor to gate
		};
		/** @brief Walks a_light's entry as FUN_1414a2530 would this frame. Render thread, after Build. */
		void WalkLight(const void* a_light, LightRooms& a_rooms);
		/** @brief Keeps the last walked light, so its edge flags become the shapes'. The engine walks only kept lights. */
		void CommitLightWalk();
		/** @brief FUN_140e14300: the light and the world camera both see unbound space, or share a room. */
		bool SharesRoom(const LightRooms& a_light) const;

	private:
		PortalViews() = default;

		struct Vec3
		{
			float x = 0.0f, y = 0.0f, z = 0.0f;
		};
		using Quad = std::array<Vec3, 4>;
		using Flags = std::array<std::uint8_t, 4>;
		/** @brief The engine's scratch on an occlusion box while its state is 1. */
		struct BoxScratch
		{
			PlaneSet set[2];
			std::array<std::uint32_t, 8> hull{};
			std::uint32_t hullCount = 0;
			std::array<std::int32_t, 6> face{ -1, -1, -1, -1, -1, -1 };
		};
		struct Camera
		{
			const std::byte* camera = nullptr;  // the NiCamera
			Vec3 eye;
			PlaneSet view;      // NiCullingProcess::SetFrustum's planes
			PlaneSet relative;  // FUN_140e16f70's camera-relative copy (box refinement)
		};

		void Walk(const void* a_graph, const void* a_startRoom, bool a_isFirst);
		/** @brief The walk's camera from an NiCamera's bytes: its eye and planes. Returns the near plane's centre, where the walk starts. */
		RE::NiPoint3 SetCamera(const std::byte* a_camera);
		/**
		 * @brief FUN_1401a43c0's body: judges the graph's planes, walks from every room holding a_nearPoint (else unbound space),
		 * finalizes unbound space's program and builds the shared nodes' frustums. Into frame, with camera.
		 */
		void WalkFrom(const void* a_graph, const RE::NiPoint3& a_nearPoint);
		/**
		 * @brief Brings the shared node and always-render indexes up to the graph's portals and always-render list. A change bumps
		 * graphVersion, since the programs' numbers or ProgramOf's answers move. a_roomsChanged: the room index was just rebuilt (and
		 * graphVersion bumped). Render thread, in Build.
		 */
		void IndexGraph(const void* a_graph, bool a_roomsChanged, bool a_listsWritten);
		/** @brief The shared nodes' frustums, as DrawWorld_BuildSceneLists builds them for the popped rooms' portals. After the walks. */
		void BuildShared();
		void BuildRoom(const void* a_room, std::uint32_t a_parent, bool a_parentUnbound, const void* a_portal, const void* a_startRoom);
		void BuildUnbound(std::uint32_t a_parent, bool a_parentUnbound, const void* a_portal, const void* a_graph);
		Program& ProgramAt(std::uint32_t a_index, bool a_unbound) { return a_unbound ? frame.unbound : frame.rooms[a_index]; }
		std::int32_t FindRoom(const void* a_room) const;
		std::uint32_t AddRoom(const void* a_room);

		void Reset(Program& a_program) const;
		static void Emit(Program& a_program, std::uint32_t a_word) { PortalModel::Emit(a_program, a_word); }
		static void EmitTest(Program& a_program, std::uint32_t a_type, std::uint32_t a_set) { PortalModel::EmitTest(a_program, a_type, a_set); }
		static void Finalize(Program& a_program) { PortalModel::Finalize(a_program); }
		static void ReopenAsOr(Program& a_program) { PortalModel::ReopenAsOr(a_program); }
		static void CompactEmptyGroups(Program& a_program) { PortalModel::CompactEmptyGroups(a_program); }
		static void Merge(Program& a_destination, const Program& a_source) { PortalModel::Merge(a_destination, a_source); }
		void CopyMasked(Program& a_out, const Program& a_parent, const void* a_portal);
		void AddPortal(Program& a_program, const void* a_portal);
		void AddOccluderTop(Program& a_program, const void* a_occluder, bool& a_needOpen);
		void AddOccluderRoom(Program& a_program, const void* a_occluder, const Program* a_parent);
		bool AddBox(Program& a_program, const void* a_box);
		void AddPlane(Program& a_program, const void* a_plane);
		Quad Corners(const void* a_quad) const;

		// The graph's reads: from the engine's objects, or from the copy a walker walks (WalkCopy).
		const Portals::GraphCopy* copy = nullptr;
		const std::byte* Obj(const void* a_object) const { return copy ? copy->Bytes(a_object) : static_cast<const std::byte*>(a_object); }
		template <class F>
		void Each(const void* a_owner, std::size_t a_head, F&& a_each) const
		{
			if (!copy) {
				PortalShapes::ForList(a_owner, a_head, a_each);
				return;
			}
			for (const void* item : copy->List(a_owner, a_head))
				a_each(item);
		}
		std::uint32_t Count(const void* a_owner, std::size_t a_head) const { return PortalShapes::ListCount(Obj(a_owner), a_head); }
		bool Plane(const void* a_occluder) const { return copy ? copy->IsPlane(a_occluder) : PortalShapes::IsPlane(a_occluder); }
		bool IsPortal(const void* a_plane) const;
		/** @brief BSMultiBoundRoom::QPointWithin (vfunc 0x3F). */
		bool RoomHolds(const void* a_room, const RE::NiPoint3& a_point) const;
		/** @brief A multibound shape's WithinFrustum (vfunc 0x29), or with a_completely its CompletelyWithinFrustum (0x2A). */
		bool ShapeWithin(const void* a_shape, const PlaneSet& a_set, bool a_completely) const;
		/** @brief A multibound shape's contains-point test (vfunc 0x2C). */
		bool ShapeContains(const void* a_shape, const RE::NiPoint3& a_point) const;
		static PlaneSet& Grow(Program& a_program, std::uint32_t a_index) { return PortalModel::Grow(a_program, a_index); }
		PlaneSet PortalPlanes(const void* a_quad, const Vec3& a_eye);
		bool TestQuadProgram(const Program& a_program, const void* a_quad);
		bool TestShapeProgram(const Program& a_program, const void* a_shape) const;
		static bool QuadVsSet(const PlaneSet& a_set, const Quad& a_quad, Flags& a_flags);
		static bool AllCornersInside(const Quad& a_quad, const PlaneSet& a_set);
		bool PortalVsSetEdges(const void* a_portal, const PlaneSet& a_set);
		bool WithinFrustumDistFirst(const void* a_quad, const PlaneSet& a_planes, const Vec3& a_eye);
		bool PlaneJudged(const void* a_plane);
		bool BoxInView(const void* a_box) const;
		bool BoxSilhouette(const void* a_box, BoxScratch& a_scratch);
		bool BoxRefine(const void* a_box, BoxScratch& a_scratch) const;

		/** @brief Encodes the words at the end of every Build, and publishes the VisibleSet once enabled. */
		void AfterBuild();
		void PublishVisible();

		/**
		 * @brief The main walk written out: once every 300 walks under CS_DCLF_PORTAL_DUMP, and once for a
		 * diagnostic capture (Diagnostics/PortalCapture.h). Lines are kept while Build walks, then written with the programs and the
		 * engine's map at AfterBuild (Diagnostics/PortalDump.cpp).
		 */
		struct Dump
		{
			bool active = false;
			bool log = false;      // the switch's dump: its lines go to the log
			bool capture = false;  // the capture's dump: its lines go to portals.txt
			std::uint32_t captureId = 0;
			std::uint32_t walks = 0;   // walks so far in this Build
			std::uint64_t builds = 0;  // Builds, for the period
			std::vector<std::string> lines;
			std::vector<const void*> startRooms;                                   // rooms holding the near point, in graph order
			ankerl::unordered_dense::map<const void*, std::uint32_t> startStates;  // the states once the graph planes were judged
			const char* viewHow = "";                                              // how the last WithinFrustumDistFirst decided
		};
		Dump dump;
		/** @brief Whether this Build takes a dump. Call once a Build. */
		bool DumpWanted();
		/** @brief The dump's first line: the camera and the walk's inputs. */
		void DumpHeader(const RE::NiPoint3& a_nearPoint, float a_near);
		/** @brief Writes the dump: occluder states, every program against the engine's map, program 1's stream. At AfterBuild. */
		void DumpFinish();
		/** @brief What a dump hands the next full judge: its frame, where its lines go, and the engine's scene list entries at the walk. */
		struct RootDumpInput
		{
			std::uint32_t frame = ~0u;
			bool log = false;
			bool capture = false;
			std::uint32_t captureId = 0;
			bool listsRead = false;
			ankerl::unordered_dense::set<const void*> listEntries;
		};
		std::mutex rootDumpLock;
		std::shared_ptr<const RootDumpInput> rootDumpInput;  // set by DumpFinish, taken by DumpJudgedRoots
		std::atomic<std::uint64_t> dumps{ 0 };               // ProgramsVersion counts them: each has every root judged again
		/** @brief Writes the engine's scene list entries by the room above each, and fills a_input's entry set. At DumpFinish. */
		void DumpSceneLists(RootDumpInput& a_input);
		/** @brief "room i" (its index in the graph's list), or "unbound". */
		std::string RoomLabel(const void* a_room) const;
		/** @brief Adds a line to the dump being taken. */
		template <class... A>
		void Note(std::format_string<A...> a_format, A&&... a_args)
		{
			if (dump.active)
				dump.lines.push_back(std::format(a_format, std::forward<A>(a_args)...));
		}

		/**
		 * @brief The capture's portal history (Diagnostics/PortalHistory.h): the walk's row and, when the graph is new to the window
		 * or changed, its description. At AfterBuild, while a capture records (Diagnostics/PortalHistoryWalk.cpp).
		 */
		void NoteHistory();
		/** @brief The graph timeline's events: a new graph, or its rooms, portals or occluders changed. Every Build; a few loads. */
		void NoteTimeline(const void* a_graph, bool a_newGraph, bool a_roomsChanged);
		/** @brief The graph's description for graph.txt. */
		std::string DescribeGraph(const void* a_graph, std::string_view a_why) const;
		struct HistoryState
		{
			std::uint32_t window = 0;                                                // the capture whose window the graph was last described in
			std::uint64_t signature = 0;                                             // the described graph's version and counts
			ankerl::unordered_dense::map<const void*, std::array<float, 4>> bounds;  // each room's world bound as last noted
			const void* timelineGraph = nullptr;
			std::uint32_t timelineRooms = 0, timelinePortals = 0, timelineOccluders = 0;
		};
		HistoryState history;

		Frame frame;  // the engine walk's: the game camera's view, what the engine's own questions read
		Camera camera;
		std::array<std::byte, 0x188> walkCamera{};            // a copy walk's camera bytes
		std::shared_ptr<const Portals::GraphCopy> graphCopy;  // Build's copy of the graph, for its context
		// DCLF's copies of the engine's shape scratch. States are 0 untested, 1 accepted, 2 rejected, and FUN_1401a4a00 resets them
		// before each walk. Edge flags persist across frames.
		ankerl::unordered_dense::map<const void*, Flags> edgeFlags;
		ankerl::unordered_dense::map<const void*, std::uint32_t> states;
		ankerl::unordered_dense::map<const void*, BoxScratch> boxes;
		ankerl::unordered_dense::set<const void*> crossed;  // portals keyed this frame
		Program temp;                                       // the engine's temp frustum (0x14332a710)
		const void* edgeGraph = nullptr;                    // the graph edgeFlags are for
		/**
		 * @brief Logs, once, a read of the walk's own state from another thread than the walk's. Its next walk rewrites
		 * that state meanwhile; other threads read a context (FrameContext). Cheap: one thread id compare.
		 */
		void NoteWalkRead() const;
		std::atomic<std::thread::id> walkThread{};            // Build's thread
		std::shared_ptr<const Portals::RoomIndex> roomIndex;  // room -> index, for the walk's contexts
		std::vector<const void*> roomList;                    // the graph's rooms roomIndex was built from, in order
		/** @brief A portal shared node, with the rooms of the first portal found with it (null: unbound space). */
		struct SharedNode
		{
			const void* node = nullptr;
			std::array<const void*, 2> rooms{};
			bool operator==(const SharedNode&) const = default;
		};
		std::vector<SharedNode> sharedNodes;                       // the graph's portals' shared nodes: graph portals, then each room's
		std::shared_ptr<const Portals::RoomIndex> sharedPrograms;  // shared node -> program, for the walk's contexts
		std::vector<const void*> alwaysRenderList;                 // the graph's always-render children alwaysRender was built from
		std::shared_ptr<const ankerl::unordered_dense::set<const void*>> alwaysRender;
		std::uint64_t graphVersion = 0;             // bumped with every new graph or room list
		std::atomic<std::uint64_t> graphListWrites{ 1 };  // NoteGraphLists
		std::uint64_t graphListsRead = 0;                 // graphListWrites when Build last read the lists
		std::atomic<std::uint64_t> graphsEnded{ 0 };      // NoteGraphEnded
		std::uint64_t edgeGraphEnded = 0;                 // graphsEnded when Build took edgeGraph
		Portals::ContextHold mainContext;
		std::uint64_t contextGeneration = 0;

		// A replaced VisibleSet is freed at a later publish once no VisibleSetHold can have it.
		std::atomic<bool> publishVisible{ false };
		org::async::PublishedValue<const VisibleSet> visibleSet;
		std::atomic<std::uint64_t> visibleGeneration{ 0 };
		std::shared_ptr<const VisibleSet> visibleOwned;  // Build's thread: the set it published last
		std::shared_ptr<const VisibleSet::GraphKeys> graphKeys;  // reused while graphVersion and the graph's counts hold
		Reports::Window visibleReports;                          // RoomVisibility's line every 300 sets

		/**
		 * @brief The main walk's cost, rooms or none, logged every report window ("[DCLF] portal walk"): Build's time with the graph copy,
		 * the walk and the encode, the rooms it reached, the program words and the copy's size. Build's thread.
		 */
		struct WalkReport
		{
			std::uint32_t walks = 0;
			double sumMs = 0.0, maxMs = 0.0, sumCopyMs = 0.0, maxCopyMs = 0.0;
			std::uint64_t sumRooms = 0, sumWords = 0;
			std::uint32_t maxRooms = 0, graphRooms = 0;
			std::size_t copyObjects = 0, copyBytes = 0;
			Reports::Window window;
			/** @brief Adds one Build with a graph, and logs the window when it is due. */
			void Add(double a_ms, double a_copyMs, std::uint32_t a_rooms, std::uint32_t a_graphRooms, std::size_t a_words, const Portals::GraphCopy* a_copy);
		};
		double copyMs = 0.0;  // this Build's graph copy
		WalkReport walkReport;

		/** @brief BSParabolicCullingProcess's view test (TestBaseVisibility3, 0x14151a050) for a light's walk. */
		struct Parabolic
		{
			Vec3 centre;
			float radius = 0.0f;
			std::array<float, 4> plane{};  // through the light, along its camera's forward (FUN_141519d20)
			bool bothSides = false;        // +0x30200 set
		};
		static bool ParabolicVisible(const Parabolic& a_parabolic, const void* a_portal);
		const Parabolic* parabolic = nullptr;  // set during a light's walk
		Frame lightFrame;
		ankerl::unordered_dense::set<const void*> lightCrossed;
		ankerl::unordered_dense::map<const void*, Flags> lightEdgeFlags;  // the last light walk's copy of edgeFlags
		bool lightFlagsPending = false;
		std::array<std::byte, 0x188> lightCamera{};
	};
}
