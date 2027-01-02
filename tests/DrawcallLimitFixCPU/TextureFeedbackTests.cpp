// Which words of the shaders' feedback the streaming worker takes for a slot's present user (TextureFeedbackWord.h).
#include "Check.h"
#include "EnginePorts/Textures/TextureFeedbackWord.h"

#include <ORGModuleServices/Async/SlotTable.h>

#include <array>
#include <cstdint>

namespace
{
	using namespace DCLF::TextureFeedback;

	constexpr std::uint32_t kEpochFrames = 1u << kEpochFrameShift;
	// The copy's frame: early, in play, and where the epoch wraps.
	constexpr std::array<std::uint32_t, 6> kFrames{ 400 * kEpochFrames, 12345678, (kLastEpoch - 1) * kEpochFrames, kLastEpoch * kEpochFrames, (kLastEpoch + 1) * kEpochFrames + 63,
		(2 * kLastEpoch + 7) * kEpochFrames };

	// As the shaders do.
	constexpr std::uint32_t Write(std::uint32_t a_frame, std::uint32_t a_tenancy, std::uint32_t a_value) { return (EpochOf(a_frame, a_tenancy) << kEpochShift) | a_value; }

	// A word a_epochs before the copy. -1 is a later copy's, which tore the read.
	constexpr std::uint32_t Before(std::uint32_t a_frame, int a_epochs) { return a_frame - static_cast<std::uint32_t>(a_epochs) * kEpochFrames; }

	void PastUsersNeverCount()
	{
		for (const std::uint32_t frame : kFrames)
			for (const std::uint32_t generation : { 0u, 1u, 16383u, 16384u, 65534u, 65535u, 0xFFFFFFFFu - 1000u })
				for (std::uint32_t users = 1; users <= 1000; ++users)
					for (int epochs = -1; epochs <= 300; ++epochs)
						CHECK(!Accepts(Write(Before(frame, epochs), TenancyOf(generation), 7), frame, TenancyOf(generation + users)));
	}

	// The slot's own words count in the copy's epoch, the one before and the one after, whatever the slot's past.
	void OwnWordsCountAtOnce()
	{
		for (const std::uint32_t frame : kFrames)
			for (std::uint32_t generation = 0; generation <= 70000; generation += 7) {
				const std::uint32_t tenancy = TenancyOf(generation);
				for (int epochs = -4; epochs <= 300; ++epochs)
					CHECK(Accepts(Write(Before(frame, epochs), tenancy, 0), frame, tenancy) == (epochs >= -1 && epochs <= 1));
			}
	}

	void EmptyWordsNeverCount()
	{
		for (std::uint32_t epoch = 0; epoch <= 2 * kLastEpoch; ++epoch)
			for (const std::uint32_t tenancy : { 0u, 1u, 4u, 65530u, kLastEpoch - 1 }) {
				CHECK(!Accepts(0, epoch * kEpochFrames, tenancy));
				CHECK(!Accepts(kValueMask, epoch * kEpochFrames, tenancy));
				const std::uint32_t written = EpochOf(epoch * kEpochFrames, tenancy);
				CHECK(written >= 1 && written <= kLastEpoch);
			}
	}

	// It shares a word with the grass buckets' flags.
	void TenanciesFitSixteenBits()
	{
		for (std::uint32_t generation = 0; generation <= 200000; ++generation)
			CHECK(TenancyOf(generation) < kLastEpoch);
		CHECK(TenancyOf(0xFFFFFFFFu) < kLastEpoch);
	}

	// A slot freed in any way, also with its table cleared or cut, comes back with another tenancy.
	void EveryReuseIsAnotherUser()
	{
		org::async::SlotTable slots;
		const std::uint32_t slot = slots.Allocate().slot;
		std::uint32_t last = TenancyOf(slots.Generation(slot));
		const auto reused = [&] {
			CHECK(slots.Allocate().slot == slot);
			const std::uint32_t now = TenancyOf(slots.Generation(slot));
			CHECK(!Accepts(Write(kFrames[1], last, 7), kFrames[1], now));
			last = now;
		};
		const auto recycle = [&] { slots.TakeRetiring([&](std::uint32_t a_slot, std::uint32_t a_generation) { slots.Recycle(a_slot, a_generation); }); };
		slots.Free(slot);
		recycle();
		reused();
		slots.Clear();
		reused();
		slots.Free(slot);
		recycle();
		CHECK(slots.TrimTop() == 0);
		reused();
	}

	void FootprintsSurvive()
	{
		CHECK(FootprintOf(Write(kFrames[1], 4, static_cast<std::uint32_t>((-9.5f + kFootprintOffset) * kFootprintScale))) == -9.5f);
	}
}

int main()
{
	PastUsersNeverCount();
	OwnWordsCountAtOnce();
	EmptyWordsNeverCount();
	TenanciesFitSixteenBits();
	EveryReuseIsAnotherUser();
	FootprintsSurvive();
}
