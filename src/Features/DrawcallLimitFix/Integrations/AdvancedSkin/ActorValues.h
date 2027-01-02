#pragma once

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace DCLF::Integrations::AdvancedSkin
{
	/** @brief One value per actor, put into each of the actor's object slots when it changes, and into a slot when it joins. */
	class ActorValues
	{
	public:
		using Actor = const void*;  // a key, never followed
		using Value = std::array<float, 4>;

		void Clear()
		{
			actors.clear();
			ownerOf.clear();
		}

		/** @brief a_actor null: the slot leaves its actor. */
		void Set(std::uint32_t a_slot, Actor a_actor)
		{
			if (ownerOf.size() <= a_slot)
				ownerOf.resize(std::size_t(a_slot) + 1);
			auto& owner = ownerOf[a_slot];
			if (owner == a_actor)
				return;
			if (owner) {
				const auto held = actors.find(owner);
				std::erase(held->second.slots, a_slot);
				std::erase(held->second.joined, a_slot);
				if (held->second.slots.empty())
					actors.erase(held);
			}
			owner = a_actor;
			if (a_actor) {
				auto& joined = actors[a_actor];
				joined.slots.push_back(a_slot);
				joined.joined.push_back(a_slot);
			}
		}

		/** @brief a_valueOf(actor) gives this frame's value. a_put(slot, value) takes the slots that need it. */
		template <class ValueOf, class Put>
		void Update(ValueOf&& a_valueOf, Put&& a_put)
		{
			for (auto& [actor, held] : actors) {
				const Value value = a_valueOf(actor);
				for (const auto slot : value != held.sent ? held.slots : held.joined)
					a_put(slot, value);
				held.sent = value;
				held.joined.clear();
			}
		}

	private:
		struct Slots
		{
			std::vector<std::uint32_t> slots, joined;  // joined: since the last Update
			Value sent{};
		};
		std::unordered_map<Actor, Slots> actors;
		std::vector<Actor> ownerOf;  // by slot
	};
}
