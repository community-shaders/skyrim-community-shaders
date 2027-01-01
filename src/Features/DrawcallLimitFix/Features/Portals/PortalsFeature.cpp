#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include "Features/DrawcallLimitFix/Features/Portals/RoomVisibility.h"

#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "Utils/VersionedRelocation.h"

#include <atomic>
#include <cstring>

namespace DCLF::Features::Portals
{
	namespace
	{
		constexpr Engine::Offset kPortalWalkCallSite{ { 36564, 0x9bf }, { 35571, 0xdb }, { 36564, 0x9d1 } };  // Main::Update -> AE 13408, the main camera's portal walk
		constexpr Engine::Offset kPortalWalk{ { 13408 }, { 13257 } };
		// The walk's setup (AE 13409) is called 0x6E bytes before the walk on every runtime.
		constexpr std::uintptr_t kSetupBeforeWalk = 0x6E;

		/**
		 * @brief The engine's main camera walk is skipped, because DCLF covers its products: IsRoomVisible is answered from PortalViews, no scene
		 * lists are built from its map, and WriteCameraRoom keeps the camera's room for the sky. The world bound refreshes of the rooms (in the
		 * setup) and of the cells' multibound nodes go too, since they race the overlapped tail's writers. The rest runs: the occluder
		 * resets, the planes' judgement (AE 106380), the frustums, the multibound results the tree loop reads, the land fade ramp and the
		 * distant objects' cull.
		 */
		namespace EngineWalk
		{
			std::atomic<bool> skip{ false };

			/** @brief AE 13409: resets occluder states and refreshes the rooms' world bounds. Skipped, only the states are reset. */
			struct Setup
			{
				static void thunk(void* a_tes, void* a_process, std::uint64_t a_arg, bool a_rooms)
				{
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
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// In the walk's function (AE 13408, SE 13257, the same code): the portal graph test before the walk, `cmp [reg+0x228], reg;
			// jz rel32` (the jz at +0x84), and the multibound nodes' world bound refresh, `call [rax+0x178]` at +0x4A8.
			constexpr std::size_t kGraphTestJump = 0x84, kMultiBoundRefresh = 0x4A8;

			bool WalkSitesMatch(std::uintptr_t a_walk)
			{
				const auto* b = reinterpret_cast<const std::uint8_t*>(a_walk);
				static constexpr std::uint8_t kGraphDisp[] = { 0x28, 0x02, 0x00, 0x00 };
				static constexpr std::uint8_t kRefresh[] = { 0xFF, 0x90, 0x78, 0x01, 0x00, 0x00 };
				return b[kGraphTestJump - 6] == 0x39 && std::memcmp(b + kGraphTestJump - 4, kGraphDisp, sizeof(kGraphDisp)) == 0 && b[kGraphTestJump] == 0x0F &&
				       b[kGraphTestJump + 1] == 0x84 && std::memcmp(b + kMultiBoundRefresh, kRefresh, sizeof(kRefresh)) == 0;
			}

			/** @brief Whether to skip the walk. Main thread, at its first call. */
			bool Decide(std::uintptr_t a_walk)
			{
				if (!Extensions::UpdateEntryInstalled() || !RoomVisibility::Installed() || !Setup::func.address()) {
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

			/**
			 * @brief The camera's room in the process's portal entry, which the skipped walk sets. Sky::Update reads it (AE 36616, SE 35606) for the
			 * room's lighting template. Main thread, after PortalViews' walk, through the engine's setter (AE 76116, SE 74392), which moves the
			 * references. Without a graph the engine leaves the room as it was.
			 */
			void WriteCameraRoom(void* a_process)
			{
				constexpr std::size_t kProcessEntry = 0x30190, kEntryCameraRoom = 0x30;
				const auto& views = PortalViews::Get();
				void* const entry = a_process ? Engine::At<void*>(static_cast<const std::byte*>(a_process), kProcessEntry) : nullptr;
				if (!entry || !views.Walked())
					return;
				const void* const previous = Engine::At<const void*>(static_cast<const std::byte*>(entry), kEntryCameraRoom);
				const void* const room = views.CameraRoom(previous);
				if (room == previous)
					return;
				static REL::Relocation<void (*)(void*, void*)> setCameraRoom{ REL::RelocationID(74392, 76116) };
				setCameraRoom(entry, const_cast<void*>(room));
			}
		}

		void OnGraphDestroyed(const SWF_EventHeader*, std::uintptr_t*, void*) { PortalViews::Get().NoteGraphEnded(); }

		/** @brief Main::Update's portal walk (AE 13408). DCLF's follows with the same camera, before the list build. */
		struct PortalWalk
		{
			static void thunk(void* a_tes, void* a_process)
			{
				// Decided once, before the first walk runs.
				static const bool skip = [] {
					const bool decided = EngineWalk::Decide(REL::Module::get().base() + kPortalWalk);
					EngineWalk::skip.store(decided, std::memory_order_relaxed);
					return decided;
				}();
				func(a_tes, a_process);
				// Only with the update entry installed (written once at PostPostLoad), which needs this thunk.
				if (Extensions::UpdateEntryInstalled())
					PortalViews::Get().Build();
				if (skip)
					EngineWalk::WriteCameraRoom(a_process);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Chained, since Preflight required a CALL. */
		void EarlyHooks()
		{
			const auto base = REL::Module::get().base();
			if (!Util::VersionedRelocation::IsCallTo(base + kPortalWalkCallSite, base + kPortalWalk))
				logger::info("[DCLF] portals: Main::Update's portal walk call is hooked by {}; DCLF's thunk chains onto it", HookSites::BranchTargetModule(base + kPortalWalkCallSite));
			stl::write_thunk_call<PortalWalk>(base + kPortalWalkCallSite);
			Extensions::NoteMainWalkInstalled();
			if (const auto setup = base + kPortalWalkCallSite - kSetupBeforeWalk; *reinterpret_cast<const std::uint8_t*>(setup) == 0xE8)
				stl::write_thunk_call<EngineWalk::Setup>(setup);
			else
				logger::info("[DCLF] portals: the walk's setup call is not a call; native keeps the engine's walk");
		}

		void Preflight()
		{
			HookSites::RequireCall("Main::Update's portal walk call", REL::Module::get().base() + kPortalWalkCallSite);
			RoomVisibility::Preflight();
		}

		void Install(Api::InstallContext& a_context)
		{
			RegisterTicketPart(TicketPart::Portals, []() -> std::shared_ptr<const void> { return PortalViews::Get().MainContext(); });
			RegisterPrograms(a_context);
			RoomVisibility::Install();
			// A new graph may have the address of one that went.
			SceneWriter::FollowCall(SWF_HOOK_PORTAL_GRAPH_DESTROY, &OnGraphDestroyed, SWF_PHASE_POST);
		}
	}

	Api::Feature Feature()
	{
		return { .name = "portals", .install = &Install, .earlyHooks = &EarlyHooks, .preflight = &Preflight };
	}
}
