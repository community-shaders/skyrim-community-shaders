#include "BipedCopySkinFix.h"

namespace
{
	/** @brief What the engine's function gets, on the caller's stack. */
	struct SkinSource
	{
		std::int32_t slot;             // 00
		std::uint32_t pad04;           // 04
		const RE::BIPOBJECT* objects;  // 08 - BipedAnim::objects
		RE::ObjectRefHandle actor;     // 10
		std::uint32_t pad14;           // 14
	};
	static_assert(sizeof(SkinSource) == 0x18);

	bool SamePart(const RE::BIPOBJECT& a_left, const RE::BIPOBJECT& a_right)
	{
		return a_left.item == a_right.item && a_left.addon == a_right.addon && a_left.part == a_right.part;
	}

	/** @brief The slot whose skin all copies of a_source's part take, or its own slot. */
	std::int32_t SkinSlot(const SkinSource& a_source)
	{
		constexpr auto kSlots = static_cast<std::int32_t>(RE::BIPED_OBJECTS::kEditorTotal);
		if (!a_source.objects || a_source.slot < 0 || a_source.slot >= kSlots)
			return a_source.slot;
		const auto& own = a_source.objects[a_source.slot];
		if (!own.item || !own.addon)
			return a_source.slot;
		std::int32_t body = -1;
		if (const auto reference = a_source.actor.get())
			if (const auto* actor = reference->As<RE::Actor>())
				if (const auto* race = actor->GetRace())
					body = static_cast<std::int32_t>(race->data.bodyObject.underlying());
		const auto hasSkin = [&](std::int32_t a_slot) { return a_source.objects[a_slot].skinTexture && SamePart(a_source.objects[a_slot], own); };
		if (body >= 0 && body < kSlots && hasSkin(body))
			return body;
		for (std::int32_t slot = 0; slot < kSlots; ++slot)
			if (hasSkin(slot))
				return slot;
		return a_source.slot;
	}

	struct SetSkin
	{
		static void thunk(const SkinSource* a_source, RE::BSGeometry* a_shape)
		{
			SkinSource source = *a_source;
			source.slot = SkinSlot(source);
			func(&source, a_shape);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

EngineFix::Result BipedCopySkinFix::Install()
{
	stl::detour_thunk<SetSkin>(REL::RelocationID(15561, 15739));
	if (!Detoured<SetSkin>())
		return Refuse("the biped's skin setter could not be hooked");
	return Result::Applied;
}
