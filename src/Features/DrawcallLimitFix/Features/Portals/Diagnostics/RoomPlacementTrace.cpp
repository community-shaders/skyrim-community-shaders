// Room placements (SWF_HOOK_CELL_PLACE_3D) in interior cells with rooms. The engine places a reference's 3D under the room whose
// shape holds the 3D's world bound centre, as the bound is at the call. Each placement's record gives that bound with the 3D's
// parent before and after, so it can be set against the final bound in the "every root" lines of the portal dump.
// While SceneWriterFramework grants cell-placement-calls, the records go to a ring of the last kRing placements, which the
// diagnostic capture lists for the player's cell (PortalCapture.h). With CS_DCLF_PORTAL_DUMP=2 each one is also logged at its
// POST, with the engine's callers; every such line starts "[DCLF] room placement:".
// A diagnostic: the hook copies what it needs, on the placing thread, and writes nothing to the engine. The ring holds no engine
// pointer that is read again: the nodes' addresses are kept as numbers, their names as copies.

#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalCapture.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "RenderGraph/FrameAnchors.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace DCLF::Features::Portals
{
	namespace RoomPlacementTrace
	{
		namespace
		{
			// The scratch words a placement keeps from its PRE to its POST.
			enum Word : std::uint32_t
			{
				kFlags,         // kKept when the POST records
				kParentBefore,  // the 3D's parent at PRE
				kParentClass,   // its RTTI name, a string in the game's image
				kBoundXY,       // the world bound centre and radius, two floats a word
				kBoundZR,
				kWorldXY,  // the world translate
				kWorldZLocalX,
				kLocalYZ,  // the local translate
			};
			static_assert(kLocalYZ < SWF_SCRATCH_WORDS);
			constexpr std::uintptr_t kKept = 1;

			// Each 3D is recorded for its first placements only, since the managed-nodes update places some again every update.
			// The count is cleared past the cap; the log's cap is larger, so a long session logs few repeats.
			constexpr std::uint32_t kPlacementsPerObject = 2;
			constexpr std::size_t kMaxTracked = 1 << 15;
			constexpr std::size_t kMaxTrackedLogged = 1 << 18;
			std::mutex trackedMutex;
			std::unordered_map<const void*, std::uint32_t> tracked;

			// The ring: the last kRing placements, about 1.8 MB once full. It is reserved at its first record. Dragonsreach alone
			// places about 2,400.
			constexpr std::size_t kRing = 8192;
			constexpr std::size_t kNameChars = 48;

			/** @brief One placement, copied at its POST. */
			struct Placement
			{
				std::uint32_t ref = 0, cell = 0, thread = 0, rooms = 0;
				std::uint64_t sequence = 0;  // placements recorded before this one
				std::array<float, 4> bound{};
				std::array<float, 3> world{}, local{}, position{};
				std::uintptr_t parentBefore = 0, parentAfter = 0, landed = 0;  // addresses, never read
				const char* classBefore = "?";  // RTTI names, strings in the game's image
				const char* classAfter = "?";
				std::uint32_t landedDepth = 0;
				enum : std::uint8_t
				{
					kNeither,
					kRoom,
					kShared,
					kNo3D,
				} landedKind = kNeither;
				bool playerCell = false, mainThread = false, taskQueue = false, recheck = false, skipLinked = false;
				std::array<char, kNameChars> name{}, landedName{};
			};

			std::mutex ringMutex;
			std::vector<Placement> ring;
			std::uint64_t recorded = 0;

			bool logging = false;           // CS_DCLF_PORTAL_DUMP=2; set at install
			const char* ringOff = "the hook was not installed";  // why the ring is off, null once on; set at install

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

			void CopyName(std::array<char, kNameChars>& a_into, const char* a_name)
			{
				a_into.fill('\0');
				for (std::size_t i = 0; a_name && a_name[i] && i + 1 < a_into.size(); ++i)
					a_into[i] = a_name[i];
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
				if (tracked.size() >= (logging ? kMaxTrackedLogged : kMaxTracked))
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

			/** @brief Fills a_placement's landing: the first BSMultiBoundRoom or BSPortalSharedNode above a_object, with its depth. */
			void Landed(const RE::NiAVObject* a_object, Placement& a_placement)
			{
				static const std::uintptr_t room = RE::VTABLE_BSMultiBoundRoom[0].address();
				static const std::uintptr_t shared = RE::VTABLE_BSPortalSharedNode[0].address();
				std::uint32_t depth = 1;
				for (const RE::NiAVObject* node = a_object->parent; node && depth <= 8; node = node->parent, ++depth) {  // lifetime-ok: at the placement hook's POST, the chain the engine just attached
					const bool isRoom = Engine::VtableIs(node, room);
					if (isRoom || Engine::VtableIs(node, shared)) {
						a_placement.landedKind = isRoom ? Placement::kRoom : Placement::kShared;
						a_placement.landed = reinterpret_cast<std::uintptr_t>(node);
						a_placement.landedDepth = depth;
						CopyName(a_placement.landedName, node->name.c_str());
						return;
					}
				}
				a_placement.landedKind = Placement::kNeither;
			}

			std::string LandedText(const Placement& a_placement)
			{
				switch (a_placement.landedKind) {
				case Placement::kRoom:
				case Placement::kShared:
					return fmt::format("{} {:#x} '{}' depth {}", a_placement.landedKind == Placement::kRoom ? "room" : "portal shared node", a_placement.landed,
						a_placement.landedName.data(), a_placement.landedDepth);
				case Placement::kNo3D:
					return "no 3D";
				default:
					return "neither";
				}
			}

			/** @brief A placement as one line. a_callers is the log's, empty for the ring's. */
			std::string Line(const Placement& p, std::string_view a_callers)
			{
				return fmt::format(
					"ref {:08X} '{}' cell {:08X}{} thread {} {}{}{} task queue {} recheck {} skip linked {} bound ({:.1f} {:.1f} {:.1f}) r {:.1f} "
					"world ({:.1f} {:.1f} {:.1f}) local ({:.1f} {:.1f} {:.1f}) ref ({:.1f} {:.1f} {:.1f}) rooms {} parent before {} {:#x} after {} {:#x} landed {}",
					p.ref, p.name.data(), p.cell, p.playerCell ? " (player's)" : "", p.thread, p.mainThread ? "main" : "other", a_callers.empty() ? "" : " caller ",
					a_callers, p.taskQueue ? "yes" : "no", p.recheck ? 1 : 0, p.skipLinked ? 1 : 0, p.bound[0], p.bound[1], p.bound[2], p.bound[3], p.world[0],
					p.world[1], p.world[2], p.local[0], p.local[1], p.local[2], p.position[0], p.position[1], p.position[2], p.rooms, p.classBefore,
					p.parentBefore, p.classAfter, p.parentAfter, LandedText(p));
			}

			void Keep(Placement& a_placement)
			{
				std::lock_guard lock(ringMutex);
				if (ring.capacity() < kRing)
					ring.reserve(kRing);
				a_placement.sequence = recorded;
				if (ring.size() < kRing)
					ring.push_back(a_placement);
				else
					ring[recorded % kRing] = a_placement;
				++recorded;
			}

			/** @brief SWF_HOOK_CELL_PLACE_3D (cell, reference, recheck, skipLinked). PRE keeps what the engine's room test reads; POST records. */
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
					a_scratch[kFlags] = kKept;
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
				if (!(a_scratch[kFlags] & kKept) || !ref)
					return;
				const auto* loaded = RoomedInterior(cell);
				const RE::NiAVObject* object = ref->GetCurrent3D();           // lifetime-ok: at the placement hook's POST
				const RE::NiNode* after = object ? object->parent : nullptr;  // lifetime-ok: at the placement hook's POST
				const auto position = ref->GetPosition();
				const auto* player = RE::PlayerCharacter::GetSingleton();
				const auto& w = a_scratch;
				Placement p;
				p.ref = ref->GetFormID();
				p.cell = cell ? cell->GetFormID() : 0;
				p.thread = ::GetCurrentThreadId();
				p.rooms = loaded ? static_cast<std::uint32_t>(loaded->multiboundRefMap.size()) : 0;
				p.bound = { Low(w[kBoundXY]), High(w[kBoundXY]), Low(w[kBoundZR]), High(w[kBoundZR]) };
				p.world = { Low(w[kWorldXY]), High(w[kWorldXY]), Low(w[kWorldZLocalX]) };
				p.local = { High(w[kWorldZLocalX]), Low(w[kLocalYZ]), High(w[kLocalYZ]) };
				p.position = { position.x, position.y, position.z };
				p.parentBefore = w[kParentBefore];
				p.classBefore = reinterpret_cast<const char*>(w[kParentClass]);
				p.parentAfter = reinterpret_cast<std::uintptr_t>(after);
				p.classAfter = ClassOf(after);
				p.playerCell = player && player->GetParentCell() == cell;
				p.mainThread = ::FrameAnchors::IsMainThread();
				p.taskQueue = RE::TaskQueueInterface::ShouldUseTaskQueue();
				p.recheck = SceneWriter::Arg<bool>(a_event, 2);
				p.skipLinked = SceneWriter::Arg<bool>(a_event, 3);
				CopyName(p.name, object ? object->name.c_str() : nullptr);
				if (object)
					Landed(object, p);
				else
					p.landedKind = Placement::kNo3D;
				Keep(p);
				if (logging)
					logger::info("[DCLF] room placement: {}", Line(p, Callers()));
			}
		}
	}

	void InstallRoomPlacementTrace()
	{
		using namespace RoomPlacementTrace;
		logging = RegisteredSwitchValue("CS_DCLF_PORTAL_DUMP") == "2";
		// The hook is its own optional family. Without it the ring and the trace are off and DCLF runs as usual.
		const auto* api = SceneWriter::Api();
		if (!api || api->abiMinor < 10) {
			ringOff = "the SceneWriterFramework provider is older than ABI minor 10 and has no room placement hook";
			if (logging)
				logger::warn("[DCLF] room placement trace off: {}", ringOff);
			return;
		}
		if (!SceneWriter::Has(SWF_CAP_CELL_PLACEMENT_CALLS)) {
			ringOff = "SceneWriterFramework did not install cell-placement-calls (another plugin patched it first; see the [SWF] log lines)";
			if (logging)
				logger::warn("[DCLF] room placement trace off: {}", ringOff);
			return;
		}
		if (!SceneWriter::SubscribeCall(SWF_HOOK_CELL_PLACE_3D, &OnPlace3D)) {
			ringOff = "SceneWriterFramework refused the room placement hook's subscription";
			return;
		}
		ringOff = nullptr;
		if (logging)
			logger::info("[DCLF] room placement trace on (CS_DCLF_PORTAL_DUMP=2): one line per room placement in an interior with rooms");
	}

	namespace CaptureDump
	{
		bool HasPlacements(std::uint32_t a_cell)
		{
			using namespace RoomPlacementTrace;
			std::lock_guard lock(ringMutex);
			return a_cell && std::ranges::any_of(ring, [&](const Placement& a_placement) { return a_placement.cell == a_cell; });
		}

		std::string PlacementText(std::uint32_t a_cell)
		{
			using namespace RoomPlacementTrace;
			if (ringOff)
				return fmt::format("Room placements are not recorded: {}.\n", ringOff);
			if (!a_cell)
				return "Room placements: the player's cell was not read.\n";
			std::vector<Placement> kept;
			std::uint64_t total = 0;
			{
				std::lock_guard lock(ringMutex);
				total = recorded;
				for (const auto& placement : ring)
					if (placement.cell == a_cell)
						kept.push_back(placement);
			}
			std::ranges::sort(kept, {}, &Placement::sequence);
			std::string text = fmt::format("Room placements in cell {:08X}: {} of the ring's last {} placements in interiors with rooms ({} recorded this session).\n", a_cell,
				kept.size(), std::min<std::uint64_t>(total, kRing), total);
			if (total > kRing && !kept.empty() && kept.front().sequence == total - kRing)
				text += "The ring's oldest placement is this cell's: earlier ones may be gone.\n";
			for (const auto& placement : kept)
				text += Line(placement, {}) + '\n';
			return text;
		}
	}
}
