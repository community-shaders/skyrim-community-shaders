// CS_DCLF_PORTAL_DUMP=2: each room placement (SWF_HOOK_CELL_PLACE_3D) in an interior cell with rooms, one line at its POST.
// Every line starts "[DCLF] room placement:". The engine places a reference's 3D under the room whose shape holds the 3D's world
// bound centre, as the bound is at the call. The line gives that bound with the 3D's parent before and after, so it can be set
// against the final bound in the "every root" lines of the portal dump.
// A diagnostic: it reads in the hook, on the placing thread, and writes nothing to the engine.

#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "RenderGraph/FrameAnchors.h"

#include <bit>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace DCLF::Features::Portals
{
	namespace RoomPlacementTrace
	{
		namespace
		{
			// The scratch words a placement keeps from its PRE to its POST.
			enum Word : std::uint32_t
			{
				kFlags,         // kLogged when the POST logs
				kParentBefore,  // the 3D's parent at PRE
				kParentClass,   // its RTTI name, a string in the game's image
				kBoundXY,       // the world bound centre and radius, two floats a word
				kBoundZR,
				kWorldXY,  // the world translate
				kWorldZLocalX,
				kLocalYZ,  // the local translate
			};
			static_assert(kLocalYZ < SWF_SCRATCH_WORDS);
			constexpr std::uintptr_t kLogged = 1;

			// Each 3D is logged for its first placements only, since the managed-nodes update places some again every update.
			constexpr std::uint32_t kPlacementsPerObject = 2;
			constexpr std::size_t kMaxTracked = 1 << 18;
			std::mutex trackedMutex;
			std::unordered_map<const void*, std::uint32_t> tracked;

			std::uintptr_t Pack(float a_low, float a_high)
			{
				return static_cast<std::uintptr_t>(std::bit_cast<std::uint32_t>(a_low)) | (static_cast<std::uintptr_t>(std::bit_cast<std::uint32_t>(a_high)) << 32);
			}
			float Low(std::uintptr_t a_word) { return std::bit_cast<float>(static_cast<std::uint32_t>(a_word)); }
			float High(std::uintptr_t a_word) { return std::bit_cast<float>(static_cast<std::uint32_t>(a_word >> 32)); }

			const char* ClassOf(const RE::NiAVObject* a_node)
			{
				const auto* rtti = a_node ? a_node->GetRTTI() : nullptr;
				return rtti && rtti->GetName() ? rtti->GetName() : "?";
			}

			/** @brief The cell's loaded data when it is an interior with rooms or a portal graph, else null. */
			const RE::LOADED_CELL_DATA* RoomedInterior(const RE::TESObjectCELL* a_cell)
			{
				if (!a_cell || !a_cell->IsInteriorCell())
					return nullptr;
				const auto* loaded = a_cell->GetRuntimeData().loadedData;  // lifetime-ok: in the placement hook, which reads the same field
				if (!loaded || (!loaded->portalGraph && loaded->multiboundRefMap.size() == 0))
					return nullptr;
				return loaded;
			}

			/** @brief Whether this placement of a_object is among its first kPlacementsPerObject. */
			bool FirstPlacements(const RE::NiAVObject* a_object)
			{
				std::lock_guard lock(trackedMutex);
				if (tracked.size() >= kMaxTracked)
					tracked.clear();
				return ++tracked[a_object] <= kPlacementsPerObject;
			}

			/** @brief The first game-code return addresses on this thread's stack, as offsets from the image base: the engine's callers. */
			std::string Callers()
			{
				const auto& module = REL::Module::get();
				const auto text = module.segment(REL::Segment::textx);
				void* frames[32]{};
				const USHORT count = ::RtlCaptureStackBackTrace(0, static_cast<DWORD>(std::size(frames)), frames, nullptr);
				std::string out;
				std::uint32_t found = 0;
				for (USHORT i = 0; i < count && found < 3; ++i) {
					const auto address = reinterpret_cast<std::uintptr_t>(frames[i]);
					if (address < text.address() || address >= text.address() + text.size())
						continue;
					out += fmt::format("{}+{:#x}", found ? " < " : "", address - module.base());
					++found;
				}
				return found ? out : std::string("none");
			}

			/** @brief The first BSMultiBoundRoom or BSPortalSharedNode above a_object, with its depth, or "neither". */
			std::string Landed(const RE::NiAVObject* a_object)
			{
				static const std::uintptr_t room = RE::VTABLE_BSMultiBoundRoom[0].address();
				static const std::uintptr_t shared = RE::VTABLE_BSPortalSharedNode[0].address();
				std::uint32_t depth = 1;
				for (const RE::NiAVObject* node = a_object->parent; node && depth <= 8; node = node->parent, ++depth) {  // lifetime-ok: at the placement hook's POST, the chain the engine just attached
					const bool isRoom = Engine::VtableIs(node, room);
					if (isRoom || Engine::VtableIs(node, shared))
						return fmt::format("{} {} '{}' depth {}", isRoom ? "room" : "portal shared node", fmt::ptr(node), node->name.c_str(), depth);
				}
				return "neither";
			}

			/** @brief SWF_HOOK_CELL_PLACE_3D (cell, reference, recheck, skipLinked). PRE keeps what the engine's room test reads; POST logs. */
			void OnPlace3D(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
			{
				const auto* cell = SceneWriter::Arg<const RE::TESObjectCELL*>(a_event, 0);
				const auto* ref = SceneWriter::Arg<const RE::TESObjectREFR*>(a_event, 1);
				if (SceneWriter::IsPre(a_event)) {
					a_scratch[kFlags] = 0;
					// Actors are placed again on every move; the trace is for the cell's placements.
					if (!ref || ref->GetFormType() == RE::FormType::ActorCharacter || !RoomedInterior(cell))
						return;
					const RE::NiAVObject* object = ref->GetCurrent3D();  // lifetime-ok: the engine's own first read in this call
					if (!object || !FirstPlacements(object))
						return;
					const RE::NiNode* parent = object->parent;  // lifetime-ok: in the placement hook, before the engine moves it
					a_scratch[kFlags] = kLogged;
					a_scratch[kParentBefore] = reinterpret_cast<std::uintptr_t>(parent);
					a_scratch[kParentClass] = reinterpret_cast<std::uintptr_t>(ClassOf(parent));
					const auto& bound = object->worldBound;
					a_scratch[kBoundXY] = Pack(bound.center.x, bound.center.y);
					a_scratch[kBoundZR] = Pack(bound.center.z, bound.radius);
					a_scratch[kWorldXY] = Pack(object->world.translate.x, object->world.translate.y);
					a_scratch[kWorldZLocalX] = Pack(object->world.translate.z, object->local.translate.x);
					a_scratch[kLocalYZ] = Pack(object->local.translate.y, object->local.translate.z);
					return;
				}
				if (!(a_scratch[kFlags] & kLogged) || !ref)
					return;
				const auto* loaded = RoomedInterior(cell);
				const RE::NiAVObject* object = ref->GetCurrent3D();           // lifetime-ok: at the placement hook's POST
				const RE::NiNode* after = object ? object->parent : nullptr;  // lifetime-ok: at the placement hook's POST
				const char* name = object ? object->name.c_str() : nullptr;
				const auto position = ref->GetPosition();
				const auto* player = RE::PlayerCharacter::GetSingleton();
				const bool playerCell = player && player->GetParentCell() == cell;
				const auto& w = a_scratch;
				logger::info(
					"[DCLF] room placement: ref {:08X} '{}' cell {:08X}{} thread {} {} caller {} task queue {} recheck {} skip linked {} bound ({:.1f} {:.1f} {:.1f}) r {:.1f} "
					"world ({:.1f} {:.1f} {:.1f}) local ({:.1f} {:.1f} {:.1f}) ref ({:.1f} {:.1f} {:.1f}) rooms {} parent before {} {} after {} {} landed {}",
					ref->GetFormID(), name ? name : "", cell ? cell->GetFormID() : 0, playerCell ? " (player's)" : "", ::GetCurrentThreadId(),
					::FrameAnchors::IsMainThread() ? "main" : "other", Callers(), RE::TaskQueueInterface::ShouldUseTaskQueue() ? "yes" : "no",
					SceneWriter::Arg<bool>(a_event, 2) ? 1 : 0, SceneWriter::Arg<bool>(a_event, 3) ? 1 : 0, Low(w[kBoundXY]), High(w[kBoundXY]), Low(w[kBoundZR]),
					High(w[kBoundZR]), Low(w[kWorldXY]), High(w[kWorldXY]), Low(w[kWorldZLocalX]), High(w[kWorldZLocalX]), Low(w[kLocalYZ]), High(w[kLocalYZ]),
					position.x, position.y, position.z, loaded ? loaded->multiboundRefMap.size() : 0, reinterpret_cast<const char*>(w[kParentClass]),
					reinterpret_cast<const void*>(w[kParentBefore]), ClassOf(after), fmt::ptr(after), object ? Landed(object) : std::string("no 3D"));
			}
		}
	}

	void InstallRoomPlacementTrace()
	{
		if (RegisteredSwitchValue("CS_DCLF_PORTAL_DUMP") != "2")
			return;
		// The hook is its own optional family. Without it the trace is off and DCLF runs as usual.
		const auto* api = SceneWriter::Api();
		if (!api || api->abiMinor < 10) {
			logger::warn("[DCLF] room placement trace off: the SceneWriterFramework provider is older than ABI minor 10 and has no room placement hook");
			return;
		}
		if (!SceneWriter::Has(SWF_CAP_CELL_PLACEMENT_CALLS)) {
			logger::warn("[DCLF] room placement trace off: SceneWriterFramework did not install cell-placement-calls (another plugin patched it first; see the [SWF] log lines)");
			return;
		}
		if (SceneWriter::SubscribeCall(SWF_HOOK_CELL_PLACE_3D, &RoomPlacementTrace::OnPlace3D))
			logger::info("[DCLF] room placement trace on (CS_DCLF_PORTAL_DUMP=2): one line per room placement in an interior with rooms");
	}
}
