// The texture streaming policy's pure functions (src/TextureStreaming/Policy.h) over a small controller: ticks, window builds that
// land late, and a holder that pins.

#undef NDEBUG
#include "TextureStreaming/MeshChunks.h"
#include "TextureStreaming/Policy.h"

#include <cassert>
#include <cmath>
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

	/** A flat ground of a_side quads a side, each a_size units and one UV repeat. */
	TextureStreaming::MeshChunks::Mesh Ground(int a_side, float a_size)
	{
		TextureStreaming::MeshChunks::Mesh mesh;
		for (int y = 0; y <= a_side; ++y)
			for (int x = 0; x <= a_side; ++x) {
				mesh.positions.push_back({ x * a_size, y * a_size, 0.0f });
				mesh.uvs.push_back({ float(x), float(y) });
			}
		for (int y = 0; y < a_side; ++y)
			for (int x = 0; x < a_side; ++x) {
				const auto at = [&](int a_x, int a_y) { return static_cast<std::uint16_t>(a_y * (a_side + 1) + a_x); };
				for (const auto index : { at(x, y), at(x + 1, y), at(x, y + 1), at(x + 1, y), at(x + 1, y + 1), at(x, y + 1) })
					mesh.indices.push_back(index);
			}
		return mesh;
	}

	bool Near(float a_left, float a_right) { return std::abs(a_left - a_right) < 0.05f; }

	// A mesh over a whole cell asks for its nearest part's resolution, from its own density, wherever its bounding sphere is.
	void MergedMeshAsksByItsParts()
	{
		using namespace TextureStreaming::MeshChunks;
		const auto chunks = Build(Ground(64, 256.0f));
		assert(chunks.size() > 16 && chunks.size() <= kMaxChunks);
		for (const auto& chunk : chunks)
			assert(Near(chunk.density, -8.0f));
		const float eye[3] = { 8192.0f, 8192.0f, 1024.0f }, down[3] = { 0.0f, 0.0f, -1.0f }, up[3] = { 0.0f, 0.0f, 1.0f };
		const std::array<float, 12> still{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
		View view;
		assert(ToModel(still, eye, down, 0.8f, view));
		// One repeat of 256 units at 1024 with 1024 pixels per radian is 256 pixels.
		const auto below = FootprintsOf(chunks, view, 1024.0f, 1.0f);
		assert(Near(below.any, -8.0f) && Near(below.inView, -8.0f));
		// Twice the pixels is one mip finer, at any resolution.
		assert(Near(FootprintsOf(chunks, view, 2048.0f, 1.0f).any, -9.0f));
		// Looking away, the estimate is no part of what is in view.
		assert(ToModel(still, eye, up, 0.8f, view));
		const auto away = FootprintsOf(chunks, view, 1024.0f, 1.0f);
		assert(Near(away.any, -8.0f) && !std::isfinite(away.inView));
		// The same ground made half the size and placed elsewhere: twice as far in its own units.
		const std::array<float, 12> placed{ 0, -0.5f, 0, 100, 0.5f, 0, 0, 200, 0, 0, 0.5f, 300 };
		const float over[3] = { 100.0f - 4096.0f, 200.0f + 4096.0f, 300.0f + 1024.0f };
		assert(ToModel(placed, over, down, 0.8f, view));
		assert(Near(FootprintsOf(chunks, view, 1024.0f, 1.0f).inView, -7.0f));
	}

	// One UV all over needs no resolution. A bad index or a triangle with no area is left out.
	void FlatUvAsksForNothing()
	{
		using namespace TextureStreaming::MeshChunks;
		auto mesh = Ground(4, 16.0f);
		for (auto& uv : mesh.uvs)
			uv = { 0.5f, 0.5f };
		assert(Build(mesh).empty());
		mesh = Ground(1, 16.0f);
		mesh.indices = { 0, 1, 900, 0, 0, 1 };
		assert(Build(mesh).empty());
		assert(!std::isfinite(FootprintsOf({}, {}, 1024.0f, 1.0f).any));
	}

	void InsideIsNotNear()
	{
		assert(InsideSphere(11999.0f, 12000.0f));
		assert(!InsideSphere(12001.0f, 12000.0f));
	}

	// Grass's floor: at 1440p a large texture keeps about a plant's height in texels, and feedback may ask for more.
	void GrassFloorIsModest()
	{
		constexpr float k = 1300.0f;
		const float floor = FootprintAtRadii(4.0f, k, 1.0f);
		assert(TopForFootprint(8192, floor, 6) == 3);
		assert(TopForFootprint(4096, floor, 5) == 2);
		assert(TopForFootprint(256, floor, 1) == 0);
		assert(FootprintAtRadii(1.0f, k, 1.0f) < floor);
	}
}

int main()
{
	GrassFloorIsModest();
	MergedMeshAsksByItsParts();
	FlatUvAsksForNothing();
	InsideIsNotNear();
	AllowanceKeepsToTheTarget();
	UnwantedWindowShrinks();
	PinHolds();
	FirstWindowShows();
	return 0;
}
