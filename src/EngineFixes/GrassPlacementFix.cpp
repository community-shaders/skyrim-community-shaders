#include "GrassPlacementFix.h"

#include <array>

namespace
{
	/** @brief The engine's Mersenne Twister. */
	struct Generator
	{
		std::uint32_t unk0 = 0;
		std::array<std::uint32_t, 624> state{};
		std::uint32_t position = 0;
		bool seeded = false;
	};
	static_assert(offsetof(Generator, position) == 0x9C4);
	static_assert(offsetof(Generator, seeded) == 0x9C8);

	/** @brief Set while this thread generates a cell's grass. */
	thread_local bool generating = false;
	thread_local Generator cellGenerator;

	Generator* Choose(Generator* a_generator)
	{
		return generating ? &cellGenerator : a_generator;
	}

	// Hooked here and not where the engine gets the game's generator, because SE inlines that in the grass code.
	struct Seed
	{
		static void thunk(Generator* a_generator, std::uint32_t a_seed)
		{
			func(Choose(a_generator), a_seed);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Draw
	{
		static std::uint32_t thunk(Generator* a_generator, std::uint32_t a_range)
		{
			return func(Choose(a_generator), a_range);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AddCellGrass
	{
		static void thunk(RE::BGSGrassManager* a_manager, RE::TESObjectCELL* a_cell, bool* a_cancel)
		{
			const bool outer = std::exchange(generating, true);
			func(a_manager, a_cell, a_cancel);
			generating = outer;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

EngineFix::Result GrassPlacementFix::Install()
{
	stl::detour_thunk<Seed>(REL::RelocationID(67017, 68275));
	stl::detour_thunk<Draw>(REL::RelocationID(67018, 68276));
	// With only one of the two, the seed and the draws would go to different generators.
	if (!Detoured<Seed, Draw>())
		return Refuse("the random generator could not be hooked");
	stl::detour_thunk<AddCellGrass>(REL::RelocationID(15204, 15372));
	return Detoured<AddCellGrass>() ? Result::Applied : Refuse("BGSGrassManager::AddCellGrass could not be hooked");
}
