#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWalk.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Extensions/EngineEvents.h"

#include <array>
#include <cstring>

namespace DCLF::Features::TreeWind::TreeWalk
{
	namespace
	{
		// SE's call is in a function of its own. AE's is in the tree manager's near list loop, right after the bones' wind.
		constexpr Engine::Offset kWalkUpdateCall{ { 27095, 0x315 }, { 26517, 0x10e } };
		constexpr std::array<std::uint8_t, 6> kWalkUpdateBytes{ 0xFF, 0x90, 0x68, 0x01, 0x00, 0x00 };
		constexpr std::size_t kUpdateSelectedSlot = 0x2D;  // NiAVObject::UpdateSelectedDownwardPass (vtable +0x168)

		// Makes the site's virtual call first.
		void Walked(RE::NiAVObject* a_tree, RE::NiUpdateData* a_data, std::uint32_t a_flags)
		{
			using Pass = void (*)(RE::NiAVObject*, RE::NiUpdateData*, std::uint32_t);
			reinterpret_cast<Pass>((*reinterpret_cast<void***>(a_tree))[kUpdateSelectedSlot])(a_tree, a_data, a_flags);
			Extensions::PushReservedMove(a_tree->GetUserData(), Api::MoveReach::WithPlacements);
		}
	}

	void Install()
	{
		if (!kWalkUpdateCall.Known())
			return;
		const auto site = REL::Module::get().base() + kWalkUpdateCall;
		SKSE::GetTrampoline().write_call<5>(site, reinterpret_cast<std::uintptr_t>(&Walked));
		REL::safe_write(site + 5, std::uint8_t{ 0x90 });
		logger::info("[DCLF] tree manager walk: its trees' update pass followed by a move event");
	}

	void Preflight()
	{
		if (kWalkUpdateCall.Known())
			HookSites::RequireBytes("the tree manager walk's update pass call", REL::Module::get().base() + kWalkUpdateCall, kWalkUpdateBytes);
	}
}
