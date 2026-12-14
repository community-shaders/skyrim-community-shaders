// The texture streaming policy's pure functions (src/TextureStreaming/Policy.h) over a small controller: ticks, window builds that
// land late, and a holder that pins.

#undef NDEBUG
#include "TextureStreaming/Policy.h"

#include <cassert>
#include <deque>

namespace
{
	using namespace TextureStreaming::Policy;

	constexpr std::uint32_t kBase = 5;

	struct Texture
	{
		std::uint32_t resident = kNoWindow;
		std::uint32_t demand = kBase;
		bool pinned = false;
		Pace pace;
		std::deque<std::uint32_t> builds;  // asked for, not there yet

		void Land()
		{
			if (builds.empty())
				return;
			const auto top = builds.front();
			builds.pop_front();
			if (Shows(pinned, resident, top))
				resident = top;
		}
		void Tick()
		{
			const std::uint32_t wanted = pinned ? 0 : demand;
			if (builds.empty() && Decide(resident, wanted, pace) != Action::None)
				builds.push_back(wanted);
		}
		// Whether the holder can draw.
		bool Pin()
		{
			pinned = true;
			if (resident == 0)
				return true;
			builds.push_back(0);
			return false;
		}
	};

	// A full window nobody on screen wants goes back to the base, unless it is pinned.
	void UnwantedWindowShrinks()
	{
		Texture texture{ .resident = 0 };
		for (std::uint32_t tick = 0; tick < 2 * kDowngradeTicks; ++tick, texture.Land())
			texture.Tick();
		assert(texture.resident == kBase);
	}

	// A pin holds whatever was resident and whatever was on its way when it was made: once its holder can draw, it always can.
	void PinHolds()
	{
		for (std::uint32_t resident = 0; resident <= kBase; ++resident)
			for (std::uint32_t before = 0; before < 2 * kDowngradeTicks; ++before) {
				Texture texture{ .resident = resident };
				for (std::uint32_t tick = 0; tick < before; ++tick) {
					texture.Land();
					texture.Tick();
				}
				bool drew = texture.Pin();
				for (std::uint32_t tick = 0; tick < 3 * kDowngradeTicks; ++tick) {
					texture.Tick();
					texture.Land();
					const bool draws = texture.resident == 0;
					assert(draws || !drew);
					drew = draws;
				}
				assert(drew);
			}
	}

	// The first window is shown whatever its size, or a pinned texture would have none at all.
	void FirstWindowShows()
	{
		assert(Shows(true, kNoWindow, kBase));
		assert(Shows(true, kBase, 0));
		assert(!Shows(true, 0, kBase));
		assert(Shows(false, 0, kBase));
	}

	// The windows take what is left under the aim, keep a tenth of the budget when nothing is, and never pass the highest share or the cap.
	void AllowanceKeepsToTheTarget()
	{
		Room room{ .budget = 1000, .aim = 780, .highest = 920 };
		assert(Allowance(room, 500) == 280);
		assert(Allowance(room, 700) == 100);
		assert(Allowance(room, 800) == 100);
		assert(Allowance(room, 860) == 60);
		assert(Allowance(room, 950) == 0);
		room.cap = 600;
		assert(Allowance(room, 500) == 100);
		assert(Allowance(room, 400) == 200);
		assert(Allowance(room, 620) == 0);
		room.cap = 5000;
		assert(Allowance(room, 500) == 280);
	}
}

int main()
{
	AllowanceKeepsToTheTarget();
	UnwantedWindowShrinks();
	PinHolds();
	FirstWindowShows();
	return 0;
}
