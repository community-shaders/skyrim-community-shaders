// Portals: the walk's thunk, the main cull input and its programs buffer, and RoomVisibility's detours.

#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include "Features/DrawcallLimitFix/Features/Portals/RoomVisibility.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Extensions/CullInputs.h"
#include "Features/DrawcallLimitFix/Core/Extensions/EngineEvents.h"
#include "Features/DrawcallLimitFix/Core/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "RenderGraph/Engine/Engine.h"
#include "Testing/Testing.h"

#include <atomic>
#include <chrono>
#include <cstring>

namespace DCLF::Features::Portals
{
	namespace
	{
		constexpr Engine::Offset kPortalWalkCallSite{ { 36564, 0x9bf }, { 35571, 0xdb }, { 36564, 0x9d1 } };  // Main::Update -> FUN_1401a43c0, the main camera's portal walk
		constexpr Engine::Offset kPortalWalk{ { 13408 }, { 13257 } };
		// The walk's setup (AE 13409, FUN_1401a4a00) is called 0x6E bytes before the walk on every runtime.
		constexpr std::uintptr_t kSetupBeforeWalk = 0x6E;

		/**
		 * The engine's main camera walk in native. Its products are covered: CS answers Main::IsRoomVisible from PortalViews, native
		 * builds no scene lists from the walk's map, and the list processes take the camera in the game half. So native skips the
		 * walk, and the world bound refreshes of the rooms (in the setup) and of the cells' multibound nodes (in the walk's function)
		 * that race the overlapped tail's writers. The rest runs as before: the occluder resets, the planes' judgement (AE 106380),
		 * the frustums, the multibound results the tree loop reads, the land fade ramp and the distant objects' cull.
		 */
		namespace EngineWalk
		{
			std::atomic<bool> skip{ false };
			std::atomic<std::uint64_t> setupNs{ 0 }, setups{ 0 }, walkNs{ 0 }, walks{ 0 };

			std::uint64_t NowNs()
			{
				return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
			}

			/** @brief FUN_1401a4a00: occluder states reset and the rooms' world bounds refreshed. Skipped: the rooms' occluders reset here. */
			struct Setup
			{
				static void thunk(void* a_tes, void* a_process, std::uint64_t a_arg, bool a_rooms)
				{
					const auto start = NowNs();
					if (!skip.load(std::memory_order_relaxed)) {
						func(a_tes, a_process, a_arg, a_rooms);
					} else {
						// Without its rooms the function resets only the graph's occluders.
						func(a_tes, a_process, a_arg, false);
						const auto* sceneNode = Engine::Global<const std::byte*>(Engine::Address::kShadowSceneNode);
						const auto* graph = sceneNode ? Engine::At<const std::byte*>(sceneNode, PortalShapes::kSceneNodeGraph) : nullptr;
						const auto* rooms = graph ? Engine::At<const std::byte* const*>(graph, PortalShapes::kGraphRooms) : nullptr;
						const std::uint32_t count = rooms && a_rooms ? Engine::At<std::uint32_t>(graph, PortalShapes::kGraphRoomCount) : 0;
						for (std::uint32_t i = 0; i < count; ++i)
							if (rooms[i])
								PortalShapes::ForList(rooms[i], PortalShapes::kRoomOccluders, [](const void* a_occluder) {
									if (a_occluder)
										*reinterpret_cast<std::uint32_t*>(static_cast<std::byte*>(const_cast<void*>(a_occluder)) + 0x40) = 0;
								});
					}
					setupNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
					setups.fetch_add(1, std::memory_order_relaxed);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// In the walk's function (AE 13408, SE 13257, the same code): the portal graph test before the walk, `cmp [reg+0x228], reg;
			// jz rel32` (the jz at +0x84), and the multibound nodes' world bound refresh, `call [rax+0x178]` at +0x4A8.
			constexpr std::size_t kGraphTestJump = 0x84, kMultiBoundRefresh = 0x4A8;

			/** @brief Whether the walk's function is the engine's code at both sites. */
			bool WalkSitesMatch(std::uintptr_t a_walk)
			{
				const auto* b = reinterpret_cast<const std::uint8_t*>(a_walk);
				static constexpr std::uint8_t kGraphDisp[] = { 0x28, 0x02, 0x00, 0x00 };
				static constexpr std::uint8_t kRefresh[] = { 0xFF, 0x90, 0x78, 0x01, 0x00, 0x00 };
				return b[kGraphTestJump - 6] == 0x39 && std::memcmp(b + kGraphTestJump - 4, kGraphDisp, sizeof(kGraphDisp)) == 0 && b[kGraphTestJump] == 0x0F &&
				       b[kGraphTestJump + 1] == 0x84 && std::memcmp(b + kMultiBoundRefresh, kRefresh, sizeof(kRefresh)) == 0;
			}

			/**
			 * @brief Main thread, the walk's first call: the walk is skipped once DCLF's walk and its room visibility answers are in.
			 * CS_DCLF_ENGINE_WALK=1 keeps it.
			 */
			bool Decide(std::uintptr_t a_walk)
			{
				if (RegisteredSwitchValue("CS_DCLF_ENGINE_WALK") == "1")
					return false;
				if (!Extensions::EntryOwnershipInstalled() || !RoomVisibility::Installed() || !Setup::func.address()) {
					logger::info("[DCLF] portals: the engine's main camera walk is kept (DCLF's room visibility is not in)");
					return false;
				}
				if (!WalkSitesMatch(a_walk)) {
					logger::warn("[DCLF] portals: the engine's main camera walk is not the engine's code; it is kept");
					return false;
				}
				// jz rel32 -> nop; jmp rel32 (the same target), and the refresh call -> a six-byte nop.
				static constexpr std::uint8_t kJump[] = { 0x90, 0xE9 };
				static constexpr std::uint8_t kNop6[] = { 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 };
				REL::safe_write(a_walk + kGraphTestJump, kJump, sizeof(kJump));
				REL::safe_write(a_walk + kMultiBoundRefresh, kNop6, sizeof(kNop6));
				logger::info("[DCLF] portals: the engine's main camera walk is skipped, with its room and multibound world bound refreshes");
				return true;
			}

			void Report()
			{
				const auto setupCount = setups.load(), walkCount = walks.load();
				const double perSetup = setupCount ? setupNs.load() / 1e3 / setupCount : 0.0;
				const double perWalk = walkCount ? walkNs.load() / 1e3 / walkCount : 0.0;
				logger::info("[DCLF] portals: engine walk {}: setup {:.2f} us, walk {:.2f} us an update ({} updates)", skip.load() ? "skipped" : "kept", perSetup, perWalk, walkCount);
			}
		}

		/** @brief The writers of a portal graph's lists that Build reads: its rooms' (a reference's 3D attached or released), and its always-render children's. */
		namespace GraphLists
		{
			/** @brief BSPortalGraph::AddRoom and RemoveRoom, the only writers of the graph's rooms (+0x40) besides its destructor. */
			template <int Writer>
			struct RoomWrite
			{
				static void thunk(void* a_graph, void* a_room)
				{
					func(a_graph, a_room);
					PortalViews::Get().NoteGraphLists();
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};
			using AddRoom = RoomWrite<0>;
			using RemoveRoom = RoomWrite<1>;

			void OnGraphEvent(const SWF_EventHeader*, std::uintptr_t*, void*) { PortalViews::Get().NoteGraphLists(); }

			void Install()
			{
				stl::detour_thunk<AddRoom>(REL::RelocationID(74405, 76129));
				stl::detour_thunk<RemoveRoom>(REL::RelocationID(74406, 76130));
				SceneWriter::Follow(SWF_EVENT_ALWAYS_RENDER, &OnGraphEvent);
				// A new graph may have the address of one that went.
				SceneWriter::FollowCall(SWF_HOOK_PORTAL_GRAPH_DESTROY, &OnGraphEvent, SWF_PHASE_POST);
			}
		}

		/** @brief The game half's main portal context, for its ticket. */
		std::shared_ptr<const void> TakeTicketPart()
		{
			return PortalViews::Get().MainContext();
		}

		/** @brief The frame's programs, for the CPU pipeline's culls and set parity (PortalViews::FramePrograms). */
		std::span<const std::uint32_t> ProgramWords()
		{
			return PortalViews::Get().FramePrograms();
		}

		/** @brief Main::Update's portal walk (FUN_1401a43c0). DCLF's walk follows it with the same camera, before the list build. */
		struct PortalWalk
		{
			static void thunk(void* a_tes, void* a_process)
			{
				// Decided once, before the first walk runs.
				static const bool decided = [] {
					const bool skip = EngineWalk::Decide(REL::Module::get().base() + kPortalWalk);
					EngineWalk::skip.store(skip, std::memory_order_relaxed);
					return true;
				}();
				(void)decided;
				const auto start = EngineWalk::NowNs();
				func(a_tes, a_process);
				EngineWalk::walkNs.fetch_add(EngineWalk::NowNs() - start, std::memory_order_relaxed);
				EngineWalk::walks.fetch_add(1, std::memory_order_relaxed);
				// Only with the entry ownership installed (written once at PostPostLoad), which needs this thunk.
				if (Extensions::EntryOwnershipInstalled())
					PortalViews::Get().Build();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Writes the walk's thunk, which the entry ownership's install requires. Chained, since Preflight required a CALL. */
		void EarlyHooks()
		{
			const auto base = REL::Module::get().base();
			if (!Engine::CallsTo(base + kPortalWalkCallSite, base + kPortalWalk))
				logger::info("[DCLF] portals: Main::Update's portal walk call is hooked by {}; DCLF's thunk chains onto it", HookSites::BranchTargetModule(base + kPortalWalkCallSite));
			stl::write_thunk_call<PortalWalk>(base + kPortalWalkCallSite);
			Extensions::NoteMainWalkInstalled();
			if (const auto setup = base + kPortalWalkCallSite - kSetupBeforeWalk; *reinterpret_cast<const std::uint8_t*>(setup) == 0xE8) {
				stl::write_thunk_call<EngineWalk::Setup>(setup);
				::Testing::RegisterExitReport(&EngineWalk::Report);
			} else
				logger::info("[DCLF] portals: the walk's setup call is not a call; native keeps the engine's walk");
		}

		void Preflight()
		{
			HookSites::RequireCall("Main::Update's portal walk call", REL::Module::get().base() + kPortalWalkCallSite);
			RoomVisibility::Preflight();
		}

		std::uint64_t ProgramsVersion()
		{
			return PortalViews::Get().ProgramsVersion();
		}

		/** @brief Each asked root's program: its room's (ProgramOf, from the scene family's records), in Core's order. */
		void Judge(Api::RootProgramsJudge& a_roots)
		{
			const auto& portals = PortalViews::Get();
			const std::size_t count = a_roots.Count();
			thread_local std::vector<const void*> nodes;
			thread_local std::vector<std::uint32_t> programs;
			nodes.resize(count);
			programs.resize(count);
			for (std::size_t i = 0; i < count; ++i)
				nodes[i] = a_roots.Root(i);
			portals.ProgramsOf(nodes, programs);
			for (std::size_t i = 0; i < count; ++i)
				a_roots.Put(i, programs[i]);
			PortalViews::Get().DumpJudgedRoots(a_roots);
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterSwitch({ .name = "CS_DCLF_PORTAL_UNIFORM_SCAN", .kind = Api::SwitchKind::Diagnostic, .description = "Evaluate portal batches with the diagnostic uniform instruction scan" });
			a_context.RegisterSwitch({ .name = "CS_DCLF_ENGINE_WALK", .kind = Api::SwitchKind::Parity,
				.description = "1: native keeps the engine's main camera walk and its world bound refreshes" });
			a_context.RegisterSwitch({ .name = "CS_DCLF_PORTAL_PARITY", .kind = Api::SwitchKind::Parity,
				.description = "1: walk the portal graph's copy at the game camera after each main walk and log where its words differ from the walk's" });
			a_context.RegisterSwitch({ .name = "CS_DCLF_PORTAL_TRACE", .kind = Api::SwitchKind::Diagnostic,
				.description = "Portal batches write each query's decision trace" });
			a_context.RegisterSwitch({ .name = "CS_DCLF_PORTAL_DUMP", .kind = Api::SwitchKind::Diagnostic,
				.description = "1: log the main camera's portal walk every 300 walks: start rooms, portals, occluders, programs; 2: also one line per root with its room, and one line per room placement of a reference in an interior with rooms. A diagnostic capture writes one dump with every root to its portals.txt whatever this is set to" });
			a_context.RegisterMainCullInput({ .name = "portals",
				.noProgram = kPortalNoProgram,
				.programsVersion = &ProgramsVersion,
				.judge = &Judge,
				.test = &PortalTest,
				.programWords = &ProgramWords });
			RegisterTicketPart(TicketPart::Portals, &TakeTicketPart);
			RegisterPrograms(a_context);
			a_context.RegisterOwnedRootsObserver({ .updateEntry = &RoomVisibility::SetLive });
			RoomVisibility::Install();
			GraphLists::Install();
			InstallRoomPlacementTrace();
		}
	}

	bool EngineWalkKept()
	{
		return !EngineWalk::skip.load(std::memory_order_relaxed);
	}

	Api::Feature Feature()
	{
		return { .name = "portals", .install = &Install, .earlyHooks = &EarlyHooks, .preflight = &Preflight };
	}
}
