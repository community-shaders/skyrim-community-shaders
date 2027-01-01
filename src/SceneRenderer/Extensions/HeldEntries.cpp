#include "SceneRenderer/Extensions/HeldEntries.h"

namespace SceneRenderer::Extensions
{
	void HeldEntries::Hold(const Context& a_context, std::uint32_t a_slot, const void* a_geometry)
	{
		if (const auto it = bySlot.find(a_slot); it != bySlot.end() && it->second != a_geometry)
			Release(a_context, a_slot);
		bySlot.try_emplace(a_slot, a_geometry);
		a_context.SetCommitLive(true);
		if (a_context.TrackedStateOf(a_geometry).veto)
			return;
		a_context.SetEntryVeto(a_geometry, Api::kVetoHold);
		a_context.Requeue(a_geometry, Api::kRequeueSlots);
	}

	void HeldEntries::Release(const Context& a_context, std::uint32_t a_slot)
	{
		const auto it = bySlot.find(a_slot);
		if (it == bySlot.end())
			return;
		const auto* geometry = it->second;
		bySlot.erase(it);
		a_context.SetCommitLive(!bySlot.empty());
		if (a_context.TrackedStateOf(geometry).veto != Api::kVetoHold)
			return;
		a_context.SetEntryVeto(geometry, 0);
		a_context.Requeue(geometry, Api::kRequeueSlots);
	}

	void HeldEntries::Clear(const Context& a_context)
	{
		while (!bySlot.empty())
			Release(a_context, bySlot.begin()->first);
	}

	void HeldEntries::Settle(const Context& a_context) const
	{
		for (const auto& [slot, geometry] : bySlot)
			if (!a_context.TrackedStateOf(geometry).veto)
				a_context.SetEntryVeto(geometry, Api::kVetoHold);
	}
}
