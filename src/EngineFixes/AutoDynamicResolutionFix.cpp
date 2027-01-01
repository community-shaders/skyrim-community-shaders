#include "AutoDynamicResolutionFix.h"

#include "EnginePorts/CodeCheck.h"
#include "Utils/VersionedRelocation.h"

EngineFix::Result AutoDynamicResolutionFix::Install()
{
	namespace CodeCheck = RenderGraph::Engine::CodeCheck;
	const auto call = REL::RelocationID(35556, 36555).address() + 0x2D;
	const auto target = Util::VersionedRelocation::GetCallTarget(call);
	if (!target || (target != REL::RelocationID(75706, 77515).address() && !CodeCheck::IsHook(target)))
		return Refuse("unexpected code at Main::DrawFrame's dynamic resolution call; another mod changed it");
	// Another plugin's hook on the call goes too, which is logged with the plugin's name.
	CodeCheck::NoteSkippedHook(GetName(), "Main::DrawFrame's dynamic resolution call", call, "always", "never runs");
	REL::safe_write(call, REL::NOP5, sizeof(REL::NOP5));
	return Result::Applied;
}
