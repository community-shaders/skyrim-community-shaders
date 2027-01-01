#include "Features/DrawcallLimitFix/Features/Portals/RoomVisibility.h"

#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"

#include <array>

namespace DCLF::RoomVisibility
{
	namespace
	{
		constexpr Engine::Offset kIsRoomVisible{ { 36618 }, { 35608 } };  // Main::IsRoomVisible(main, node)
		// Its callers: AE 18894, Actor::UpdateRefLight and AE 41381, each passing the node at +0x30 of the reference's 3D.
		constexpr std::array<Engine::Offset, 3> kCallSites{ { { { 18894, 0xc8 }, { 18463, 0xc8 } }, { { 19677, 0x22 }, { 19251, 0x22 } }, { { 41381, 0x167 }, { 40367, 0xe4 } } } };

		bool installed = false;

		/** @brief One type per site, so a site another plugin hooked calls on through its own hook. */
		template <std::size_t>
		struct IsRoomVisible
		{
			static bool thunk(void* a_main, RE::NiNode* a_node)
			{
				const auto visible = PortalViews::Get().RoomVisible(a_node);
				return visible ? *visible : func(a_main, a_node);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		// Preflight checked the calls before any hook was written.
		const auto base = REL::Module::get().base();
		static_assert(std::tuple_size_v<decltype(kCallSites)> == 3);
		stl::write_thunk_call<IsRoomVisible<0>>(base + kCallSites[0]);
		stl::write_thunk_call<IsRoomVisible<1>>(base + kCallSites[1]);
		stl::write_thunk_call<IsRoomVisible<2>>(base + kCallSites[2]);
		installed = true;
		logger::info("[DCLF] room visibility: Main::IsRoomVisible's calls answered from DCLF's portal walk");
	}

	bool Installed()
	{
		return installed;
	}

	void Preflight()
	{
		const auto base = REL::Module::get().base();
		for (const auto site : kCallSites)
			HookSites::RequireSkippingCall("a Main::IsRoomVisible call", base + site, "while DCLF runs", base + kIsRoomVisible);
	}
}
