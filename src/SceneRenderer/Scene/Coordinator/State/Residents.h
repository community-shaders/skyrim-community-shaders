#pragma once

#include "SceneRenderer/Scene/Coordinator/State/Slots.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

// The resident slots, and the pipelines and materials they keep alive.

namespace SceneRenderer::Scene
{
	struct CoordinatorResidents
	{
		static constexpr std::uint32_t kNotResident = ~0u;
		std::vector<std::uint32_t> residents;
		std::vector<std::uint32_t> residentPos;
		std::vector<std::uint8_t> residentFading;  // by slot: bound by a fade's pass, for a resident
		// Recount every slot, not only those NoteResidentTouched named.
		bool residentMaintenanceDirty = true;
		/** @brief A slot is in one list at a time. */
		struct SlotMembers
		{
			std::vector<std::vector<std::uint32_t>> lists;
			std::vector<std::uint32_t> position;
			void Add(std::uint32_t a_key, std::uint32_t a_slot)
			{
				auto& list = GrownTo(lists, a_key);
				GrownTo(position, a_slot, ~0u) = static_cast<std::uint32_t>(list.size());
				list.push_back(a_slot);
			}
			void Remove(std::uint32_t a_key, std::uint32_t a_slot)
			{
				auto& list = lists[a_key];
				const std::uint32_t at = position[a_slot];
				const std::uint32_t moved = list.back();
				list[at] = moved;
				position[moved] = at;
				list.pop_back();
				position[a_slot] = ~0u;
			}
			std::size_t Count(std::uint32_t a_key) const { return a_key < lists.size() ? lists[a_key].size() : 0; }
			void Clear()
			{
				lists.clear();
				position.clear();
			}
		};
		struct ResidentCounted
		{
			static constexpr std::uint32_t kNone = ~0u;
			std::uint32_t pipeline = kNone, material = kNone;
			const void* geometry = nullptr;
			bool fading = false;
		};
		std::vector<ResidentCounted> residentCounted;
		std::vector<std::uint32_t> residentsTouched;
		SlotMembers pipelineMembers;
		std::vector<std::uint32_t> materialMembers;  // by slot: resident count
		// Cleared where no resident holds them.
		std::vector<std::uint32_t> joinMarkedPipelines, joinMarkedMaterials;
		// Keeps its pipeline and material used, so they are built and resolved before the switch.
		struct StagedBinding
		{
			SlotReference pipeline, material;
		};
		ankerl::unordered_dense::map<std::uint32_t, StagedBinding> stagedBindings;
		std::vector<ResidentCounted> stagedCounted;
		SlotMembers stagedPipelineMembers;
		// A fading object is keyed to its blended forward pipeline, and otherwise to its opaque one. Once it has switched it holds both until it
		// leaves, so a switch never waits for a pipeline it just gave up.
		std::vector<SlotReference> fadeCompanions;
		SlotMembers fadeCompanionMembers;
		// A resident the engine hides, such as a shield's symbol or a water LOD tile, leaves the set but may be shown again without a scene
		// change, so its pipeline stays used until it is shown or detached.
		ankerl::unordered_dense::map<const RE::BSGeometry*, SlotReference> hiddenHolds;
		std::vector<std::uint32_t> hiddenHoldCount;    // by pipeline
		std::vector<std::uint32_t> hiddenHoldTouched;  // pipelines to recount
	};
}
