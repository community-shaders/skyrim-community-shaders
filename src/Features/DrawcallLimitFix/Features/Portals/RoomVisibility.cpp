// RoomVisibility: the detour of Main::IsRoomVisible's three calls (job threads), answered from PortalViews' VisibleSet while DCLF runs.
#include "Features/DrawcallLimitFix/Features/Portals/RoomVisibility.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"

#include <array>
#include <atomic>

namespace DCLF::RoomVisibility
{
	namespace
	{
		using Set = PortalViews::VisibleSet;

		constexpr Engine::Offset kIsRoomVisible{ { 36618 }, { 35608 } };  // Main::IsRoomVisible(main, node)
		// Its callers, from Ghidra on AE 1.6.1170 and SE 1.5.97: FUN_1402b41a0, Actor::UpdateRefLight and FUN_140771520, each passing the node at +0x30 of the reference's 3D.
		constexpr std::array<Engine::Offset, 3> kCallSites{ { { { 18894, 0xc8 }, { 18463, 0xc8 } }, { { 19677, 0x22 }, { 19251, 0x22 } }, { { 41381, 0x167 }, { 40367, 0xe4 } } } };

		bool installed = false;
		// Whether DCLF runs this frame (Main::Update's entry, the main thread; read by the job threads' calls during the frame).
		std::atomic<bool> live{ false };
		std::atomic<std::uint64_t> answered{ 0 }, engineAnswered{ 0 };

		/**
		* @brief The three calls of Main::IsRoomVisible: DCLF's answer while it runs, else what the call held. One type per site, so a
		* site another plugin hooked calls on through its own hook.
		*/
		template <std::size_t>
		struct IsRoomVisible
		{
			static bool thunk(void* a_main, RE::NiNode* a_node)
			{
				const PortalViews::VisibleSetHold hold;
				if (hold && live.load(std::memory_order_acquire)) {
					answered.fetch_add(1, std::memory_order_relaxed);
					return hold->Visible(a_node).visible;
				}
				engineAnswered.fetch_add(1, std::memory_order_relaxed);
				return func(a_main, a_node);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		if (installed)
			return;
		// Preflight checked the calls before any hook was written.
		const auto base = REL::Module::get().base();
		PortalViews::Get().PublishVisibleSets();
		static_assert(std::tuple_size_v<decltype(kCallSites)> == 3);
		stl::write_thunk_call<IsRoomVisible<0>>(base + kCallSites[0]);
		stl::write_thunk_call<IsRoomVisible<1>>(base + kCallSites[1]);
		stl::write_thunk_call<IsRoomVisible<2>>(base + kCallSites[2]);
		installed = true;
		logger::info("[DCLF] room visibility (T7f checklist item 3): Main::IsRoomVisible's calls answered from PortalViews' VisibleSet while DCLF runs");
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

	void SetLive()
	{
		live.store(true, std::memory_order_release);
	}

	bool DclfAnswer(const void* a_key)
	{
		const PortalViews::VisibleSetHold hold;
		return !hold || hold->Visible(a_key).visible;
	}

	Answers Take()
	{
		return { answered.exchange(0, std::memory_order_relaxed), engineAnswered.exchange(0, std::memory_order_relaxed) };
	}
}
