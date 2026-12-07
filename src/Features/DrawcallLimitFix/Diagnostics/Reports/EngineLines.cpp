#include "Engine.h"

#include "Schedule.h"
#include "Features/DrawcallLimitFix/Diagnostics/Engine/Registrations.h"
#include "Features/DrawcallLimitFix/Diagnostics/Engine/ReleaseGuard.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"

// The engine area's report lines, except the primary cull's.

namespace DCLF::Reports
{
	std::string ReleaseGuardLine()
	{
		if (!ReleaseGuard::Installed())
			return {};
		const auto c = ReleaseGuard::Take();
		return fmt::format("[DCLF] release guard (T6b3e, CS_DCLF_RELEASE_GUARD): engine objects' last releases on DCLF's threads: scene lane {}, executor/pool {} "
						   "({} without a class name){}{}{}{}",
			c.lane, c.pool, c.unnamed, c.lane || c.pool ? " <- LANE ENGINE RELEASE; first: " : " <- OK", c.first ? c.first : "", c.lane || c.pool ? ", last: " : "",
			(c.lane || c.pool) && c.last ? c.last : "");
	}

	std::string LifetimeLine()
	{
		const auto c = Engine::Lifetime::TakeCounts();
		const bool check = Engine::Lifetime::CheckEnabled();
		if (!check && !c.offChainFadeNodes && !c.unreadableSkins)
			return {};
		const auto freed = [&](std::uint64_t a_freed) { return check ? fmt::format(" ({} named freed objects)", a_freed) : std::string(); };
		// A freed object refused is a read the accessors stopped, normal for a frame or two after the engine releases a 3D. One refused for
		// 10 s or more means DCLF keeps the stale object.
		const char* verdict = c.persistent ? " <- STALE ENGINE POINTERS KEPT (refused 10 s or more); first: " :
		                      c.freedFadeNodes || c.freedSkins ? " <- freed objects refused, not read; first: " :
		                                                         " <- OK";
		return fmt::format("[DCLF] engine lifetimes (Engine::Lifetime{}): fade nodes refused off their geometry's chain {}{}; skins refused, not under their "
						   "actor's 3D {}{}{}{}",
			check ? ", CS_DCLF_LIFETIME_CHECK" : "", c.offChainFadeNodes, freed(c.freedFadeNodes), c.unreadableSkins, freed(c.freedSkins), verdict, c.examples);
	}
}
