#include "Features/CameraLatencyFix/LookHooks.h"

#include "Features/CameraLatencyFix/InputTap.h"
#include "Features/CameraLatencyFix/UpdateChain.h"
#include "RenderGraph/Engine/CodeCheck.h"

#include <ankerl/unordered_dense.h>

namespace CameraLatency::LookHooks
{
	namespace
	{
		namespace CC = RenderGraph::Engine::CodeCheck;

		// The most branches into other modules listed for one function.
		constexpr std::size_t kMaxBranchesListed = 8;

		/** @brief Whether a_address is committed executable memory: a vtable's entries are, the next vtable's RTTI pointer is not. */
		bool IsCode(std::uintptr_t a_address)
		{
			MEMORY_BASIC_INFORMATION info{};
			return a_address && VirtualQuery(reinterpret_cast<LPCVOID>(a_address), &info, sizeof(info)) && info.State == MEM_COMMIT &&
			       (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
		}

		/** @brief The module a_address leads to, marked when it is Community Shaders, or the game and the offset. */
		std::string Where(std::uintptr_t a_address)
		{
			const auto to = CC::FollowJumps(a_address);
			if (CC::InGameCode(to))
				return fmt::format("the game (+{:#x})", CC::Offset(to));
			const bool own = CC::ModuleAt(to) == CC::OwnModule();
			return fmt::format("{}{}", CC::ModuleName(a_address), own ? " (CS)" : "");
		}

		/**
		* @brief Other modules a game function reaches: an entry that jumps out, and rel32 calls or jumps inside its unwind range that
		* lead into a loaded module other than the game. Empty for a function as the game shipped it.
		*/
		std::vector<std::string> Patches(std::uintptr_t a_function)
		{
			std::vector<std::string> out;
			std::uintptr_t from = a_function;
			if (CC::StartsWithHook(a_function)) {
				out.push_back(fmt::format("entry jumps to {}", Where(a_function)));
				from += *reinterpret_cast<const std::uint8_t*>(a_function) == 0xE9 ? 5 : 6;
			}
			DWORD64 base = 0;
			const auto* entry = RtlLookupFunctionEntry(a_function, &base, nullptr);
			if (!entry)
				return out;
			const std::uintptr_t end = static_cast<std::uintptr_t>(base) + entry->EndAddress;
			std::size_t listed = 0;
			for (auto at = from; at + 5 <= end; ++at) {
				const auto op = *reinterpret_cast<const std::uint8_t*>(at);
				if (op != 0xE8 && op != 0xE9)
					continue;
				const auto target = CC::BranchTarget(at);
				if (CC::InGameCode(target) || !IsCode(target))
					continue;
				const auto module = CC::ModuleAt(CC::FollowJumps(target));
				if (!module || reinterpret_cast<std::uintptr_t>(module) == REL::Module::get().base())
					continue;
				if (++listed > kMaxBranchesListed) {
					out.push_back("more branches not listed");
					break;
				}
				out.push_back(fmt::format("{} at +{:#x} to {}", op == 0xE8 ? "call" : "jump", at - a_function, Where(target)));
			}
			return out;
		}

		std::string Join(const std::vector<std::string>& a_parts)
		{
			std::string text;
			for (const auto& part : a_parts)
				text += (text.empty() ? "" : "; ") + part;
			return text;
		}

		struct Table
		{
			const char* name;
			REL::VariantID id;
			std::size_t cap;  // more slots than the class has: the scan stops at the first entry that is not code
		};

		struct Function
		{
			const char* name;
			REL::RelocationID id;
		};
	}

	std::vector<std::string> Lines()
	{
		std::vector<std::string> lines;

		// Camera Latency Fix's own hooks.
		auto own = UpdateChain::OwnHooks();
		for (auto& hook : InputTap::OwnHooks())
			own.push_back(hook);
		if (own.empty())
			lines.push_back("CS's hooks: none installed");
		for (const auto& hook : own) {
			std::uintptr_t now = 0;
			if (hook.slot)
				now = *reinterpret_cast<const std::uintptr_t*>(hook.site);
			else if (const auto op = *reinterpret_cast<const std::uint8_t*>(hook.site); op == 0xE8 || op == 0xE9)
				now = CC::BranchTarget(hook.site);
			std::string held;
			if (!now)
				held = "overwritten: the site is no longer a branch, so CS's hook does not run";
			else if (CC::ModuleAt(CC::FollowJumps(now)) == CC::OwnModule())
				held = "held by CS";
			else
				held = fmt::format("taken over by {}: CS's hook runs only if it calls on", Where(now));
			std::string next = fmt::format("calls on to {}", Where(hook.next));
			if (CC::InGameCode(CC::FollowJumps(hook.next)))
				if (const auto patches = Patches(CC::FollowJumps(hook.next)); !patches.empty())
					next += fmt::format(" (patched: {})", Join(patches));
			std::string dropped;
			if (hook.replaced && !CC::InGameCode(CC::FollowJumps(hook.replaced)))
				dropped = fmt::format("; replaced {}'s hook, which does not run", Where(hook.replaced));
			lines.push_back(fmt::format("CS hook {}: {}; {}{}", hook.name, held, next, dropped));
		}

		// The vtables of everything between a mouse report and the camera's rotation.
		const Table tables[] = {
			{ "PlayerCharacter", RE::VTABLE_PlayerCharacter[0], 0x200 },
			{ "PlayerCamera", RE::VTABLE_PlayerCamera[0], 0x10 },
			{ "FirstPersonState", RE::VTABLE_FirstPersonState[0], 0x20 },
			{ "FirstPersonState (input handler)", RE::VTABLE_FirstPersonState[1], 0x10 },
			{ "ThirdPersonState", RE::VTABLE_ThirdPersonState[0], 0x20 },
			{ "ThirdPersonState (input handler)", RE::VTABLE_ThirdPersonState[1], 0x10 },
			{ "HorseCameraState", RE::VTABLE_HorseCameraState[0], 0x20 },
			{ "HorseCameraState (input handler)", RE::VTABLE_HorseCameraState[1], 0x10 },
			{ "DragonCameraState", RE::VTABLE_DragonCameraState[0], 0x20 },
			{ "DragonCameraState (input handler)", RE::VTABLE_DragonCameraState[1], 0x10 },
			{ "FreeCameraState", RE::VTABLE_FreeCameraState[0], 0x20 },
			{ "FreeCameraState (input handler)", RE::VTABLE_FreeCameraState[1], 0x10 },
			{ "LookHandler", RE::VTABLE_LookHandler[0], 0x10 },
			{ "PlayerControls [0]", RE::VTABLE_PlayerControls[0], 0x10 },
			{ "PlayerControls [1]", RE::VTABLE_PlayerControls[1], 0x10 },
			{ "PlayerControls [2]", RE::VTABLE_PlayerControls[2], 0x10 },
			{ "PlayerControls [3]", RE::VTABLE_PlayerControls[3], 0x10 },
			{ "MovementHandlerAgentPlayerControls [0]", RE::VTABLE_MovementHandlerAgentPlayerControls[0], 0x10 },
			{ "MovementHandlerAgentPlayerControls [1]", RE::VTABLE_MovementHandlerAgentPlayerControls[1], 0x10 },
			{ "MovementHandlerAgentPlayerControls [2]", RE::VTABLE_MovementHandlerAgentPlayerControls[2], 0x10 },
			{ "MenuControls [0]", RE::VTABLE_MenuControls[0], 0x10 },
			{ "MenuControls [1]", RE::VTABLE_MenuControls[1], 0x10 },
			{ "BSWin32MouseDevice", RE::VTABLE_BSWin32MouseDevice[0], 0x20 },
		};
		// A function inherited into several vtables is reported once.
		ankerl::unordered_dense::set<std::uintptr_t> seen;
		std::size_t found = 0;
		for (const auto& table : tables) {
			const auto vtable = REL::Relocation<std::uintptr_t>{ table.id }.address();
			if (!vtable)
				continue;
			for (std::size_t i = 0; i < table.cap; ++i) {
				const auto entry = reinterpret_cast<const std::uintptr_t*>(vtable)[i];
				if (!IsCode(entry))
					break;
				if (!CC::InGameCode(entry)) {
					// CS's own slots are listed above with what they call on to.
					if (CC::ModuleAt(CC::FollowJumps(entry)) == CC::OwnModule())
						continue;
					lines.push_back(fmt::format("{} slot {:#x}: replaced by {}", table.name, i, Where(entry)));
					++found;
					continue;
				}
				if (!seen.insert(entry).second)
					continue;
				if (const auto patches = Patches(entry); !patches.empty()) {
					lines.push_back(fmt::format("{} slot {:#x} (+{:#x}): {}", table.name, i, CC::Offset(entry), Join(patches)));
					++found;
				}
			}
		}

		// The input poll and the camera's update, which no vtable above reaches.
		const Function functions[] = {
			{ "PlayerCamera::Update", REL::RelocationID(49852, 50784) },
			{ "BSInputDeviceManager::PollInputDevices", REL::RelocationID(67315, 68617) },
			{ "BSWin32MouseDevice::Poll", REL::RelocationID(67491, 68802) },
			{ "Poll controls job", REL::RelocationID(35575, 36578) },
		};
		for (const auto& function : functions) {
			const auto address = function.id.address();
			if (!seen.insert(address).second)
				continue;
			if (const auto patches = Patches(address); !patches.empty()) {
				lines.push_back(fmt::format("{} (+{:#x}): {}", function.name, CC::Offset(address), Join(patches)));
				++found;
			}
		}
		if (!found)
			lines.push_back("other modules: none hooks the camera states, look handler, player controls, movement agent, mouse device or PlayerCharacter");
		return lines;
	}
}
