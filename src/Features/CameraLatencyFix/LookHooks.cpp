#include "Features/CameraLatencyFix/LookHooks.h"

#include "EnginePorts/CodeCheck.h"
#include "Features/CameraLatencyFix/InputTap.h"
#include "Features/CameraLatencyFix/LateLook.h"
#include "Features/CameraLatencyFix/UpdateChain.h"
#include "Utils/CodeAddress.h"

namespace CameraLatency::LookHooks
{
	namespace
	{
		namespace CC = RenderGraph::Engine::CodeCheck;

		std::string Where(std::uintptr_t a_address)
		{
			const auto to = CC::FollowJumps(a_address);
			if (CC::InGameCode(to))
				return fmt::format("the game (+{:#x})", CC::Offset(to));
			const bool own = CC::IsOwnCode(to);
			return fmt::format("{}{}", CC::ModuleName(a_address), own ? " (CS)" : "");
		}
	}

	std::vector<std::string> Lines()
	{
		auto own = UpdateChain::OwnHooks();
		for (auto& hook : InputTap::OwnHooks())
			own.push_back(hook);
		for (auto& hook : LateLook::OwnHooks())
			own.push_back(hook);
		std::vector<std::string> lines;
		for (const auto& hook : own) {
			std::uintptr_t now = 0;
			if (hook.slot)
				now = *reinterpret_cast<const std::uintptr_t*>(hook.site);
			else if (const auto op = *reinterpret_cast<const std::uint8_t*>(hook.site); op == 0xE8)
				now = CC::BranchTarget(hook.site);
			else  // a detour may be any kind of jump
				now = reinterpret_cast<std::uintptr_t>(Util::CodeAddress::JumpTarget(reinterpret_cast<const void*>(hook.site)));
			std::string held;
			if (!now)
				held = "overwritten: the site no longer calls or jumps, so CS's hook does not run";
			else if (CC::IsOwnCode(CC::FollowJumps(now)))
				held = "held by CS";
			else
				held = fmt::format("taken over by {}: CS's hook runs only if it calls on", Where(now));
			lines.push_back(fmt::format("{}: {}; calls on to {}", hook.name, held, Where(hook.next)));
		}
		return lines;
	}
}
