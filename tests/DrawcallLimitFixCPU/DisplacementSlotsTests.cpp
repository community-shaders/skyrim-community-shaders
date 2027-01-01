// The water displacement's slots: every step finds a pass that runs after the step before it and writes its texture.
#include "Check.h"
#include "EnginePorts/ImageSpace/DisplacementSlots.h"

using RenderGraph::Engine::ImageSpace::DisplacementPass;
using RenderGraph::Engine::ImageSpace::SlotCursor;
using RenderGraph::Engine::ImageSpace::SlotWritesSecond;

namespace
{
	/** Every sequence of a_length steps, three passes and two textures each: the passes taken only move forward. */
	void PassesRunInOrder()
	{
		constexpr int kLength = 5, kChoices = 6;
		int sequences = 1;
		for (int i = 0; i < kLength; ++i)
			sequences *= kChoices;
		for (int sequence = 0; sequence < sequences; ++sequence) {
			SlotCursor cursor{ .slots = 2 * kLength + 1 };
			int last = -1;
			for (int i = 0, rest = sequence; i < kLength; ++i, rest /= kChoices) {
				const auto pass = static_cast<DisplacementPass>(rest % 3);
				const bool second = rest % kChoices >= 3;
				Check(cursor.Take(pass, second), "a build with two slots a step has one for every step");
				Check(SlotWritesSecond(cursor.slot) == second, "the slot writes the step's texture");
				const int place = static_cast<int>(cursor.slot) * 3 + static_cast<int>(pass);
				Check(place > last, "a pass runs after the one before it");
				last = place;
			}
		}
	}

	void SharesASlot()
	{
		SlotCursor cursor{ .slots = 4 };
		Check(cursor.Take(DisplacementPass::TexOffset, true) && cursor.slot == 0, "the first step takes the first slot");
		Check(cursor.Take(DisplacementPass::Ripple, true) && cursor.slot == 0, "a later pass of the same texture stays in the slot");
		Check(cursor.Take(DisplacementPass::Ripple, true) && cursor.slot == 2, "the same pass again needs the texture's next slot");
	}

	void StopsWhenFull()
	{
		SlotCursor cursor{ .slots = 2 };
		Check(cursor.Take(DisplacementPass::Heightmap, true) && cursor.Take(DisplacementPass::Heightmap, false), "two steps fill two slots");
		Check(!cursor.Take(DisplacementPass::Heightmap, true), "a third finds none");
		Check(cursor.slot == 1, "a refused step moves nothing");
		SlotCursor none;
		Check(!none.Take(DisplacementPass::TexOffset, true), "a build without slots has none");
	}
}

int main()
{
	PassesRunInOrder();
	SharesASlot();
	StopsWhenFull();
	return failures ? 1 : 0;
}
