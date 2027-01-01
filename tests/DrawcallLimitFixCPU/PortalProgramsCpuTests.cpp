// The portal programs' forms on the CPU, over the encoder's own words: PortalBytecode::Run (the reference), PortalModel::Visible, the walk
// of one bound (PortalTestCpu, and PortalProgramWalk, which the strict lights' gates use) and the batch at every kernel the CPU has.
#include "Check.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramsCpu.h"
#include "SceneRenderer/Render/Direct/CullSimd.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <span>
#include <vector>

namespace
{
	using Level = SceneRenderer::Direct::Simd::Level;
	Level s_level = Level::Sse;  // the kernels the batch uses
}

// The game's own reads a switch and logs; here the test sets the level.
SceneRenderer::Direct::Simd::Level SceneRenderer::Direct::Simd::Supported()
{
	return s_level;
}

namespace
{
	using namespace DCLF;

	/** @brief A finalized program of a_tests random tests that only jump forward, as Finalize leaves them. */
	PortalModel::Program RandomProgram(std::mt19937& a_random, std::uint32_t a_tests)
	{
		std::uniform_real_distribution<float> value(-10.0f, 10.0f);
		PortalModel::Program program;
		program.ops.resize(2 * a_tests + 3);
		program.sets.resize(a_tests);
		for (std::uint32_t i = 0; i < a_tests; ++i) {
			const auto target = [&] {
				const auto to = i + 1 + a_random() % (a_tests - i + 1);
				return to < a_tests ? 2 * to : 2 * a_tests + (to - a_tests);
			};
			program.ops[2 * i] = { (a_random() & 1) ? PortalBytecode::kPortal : PortalBytecode::kOccluder, target(), target() };
			program.ops[2 * i + 1].word = i;
			program.sets[i].mask = a_random() & 63;
			for (auto& plane : program.sets[i].plane)
				for (auto& x : plane)
					x = value(a_random);
		}
		program.ops[2 * a_tests].word = PortalBytecode::kAccept;
		program.ops[2 * a_tests + 1].word = PortalBytecode::kReject;
		program.freeOp = 2 * a_tests;
		program.freePlane = a_tests;
		program.finalized = true;
		program.skipView = (a_random() & 1) != 0;
		return program;
	}

	struct Bounds
	{
		std::vector<float> x, y, z, r;
		std::vector<std::uint16_t> lanes;
	};

	Bounds RandomBounds(std::mt19937& a_random, std::uint32_t a_count, std::span<const PortalModel::PlaneSet> a_sets)
	{
		std::uniform_real_distribution<float> value(-10.0f, 10.0f);
		Bounds bounds;
		for (std::uint32_t i = 0; i < a_count; ++i) {
			const float x = value(a_random), y = value(a_random), z = value(a_random);
			float r = std::abs(value(a_random));
			switch (a_random() % 4) {
			case 0:
				r = 0.0f;
				break;
			case 1:
				if (!a_sets.empty()) {
					// Touches a plane, where <= and < part.
					const auto& n = a_sets[a_random() % a_sets.size()].plane[a_random() % 6];
					r = std::abs(((n[1] * y + n[0] * x) + z * n[2]) - n[3]);
				}
				break;
			default:
				break;
			}
			bounds.x.push_back(x), bounds.y.push_back(y), bounds.z.push_back(z), bounds.r.push_back(r);
			// The batch is given a list of lanes, not a range.
			if (a_random() % 5)
				bounds.lanes.push_back(static_cast<std::uint16_t>(i));
		}
		return bounds;
	}

	void CompareForms(std::uint32_t a_trials, Level a_most)
	{
		std::mt19937 random(0x50504350);
		std::uint32_t visible = 0, culled = 0;
		for (std::uint32_t trial = 0; trial < a_trials; ++trial) {
			// Program 0 is unbound space, the others are rooms. One room was not reached.
			std::vector<PortalModel::Program> programs;
			for (std::uint32_t p = 0; p < 4; ++p)
				programs.push_back(RandomProgram(random, 1 + random() % 40));
			std::vector<PortalModel::EncodeEntry> entries;
			for (std::uint32_t p = 0; p < programs.size(); ++p)
				entries.push_back({ p == 3 ? nullptr : &programs[p], random() % 5, p != 0 });
			PortalModel::PlaneSet view;
			view.mask = random() & 63;
			std::uniform_real_distribution<float> value(-10.0f, 10.0f);
			for (auto& plane : view.plane)
				for (auto& x : plane)
					x = value(random);
			std::vector<std::uint32_t> words;
			PortalModel::Encode(view, entries, words, [](const PortalModel::EncodeError&) { CHECK(false); });
			for (std::uint32_t p = 0; p <= programs.size(); ++p) {  // one past the last: no program
				const auto sets = p < programs.size() ? std::span<const PortalModel::PlaneSet>(programs[p].sets) : std::span<const PortalModel::PlaneSet>();
				const auto bounds = RandomBounds(random, 1 + random() % 90, sets);
				std::vector<int> expected(bounds.x.size());
				for (std::size_t i = 0; i < bounds.x.size(); ++i) {
					const float c[]{ bounds.x[i], bounds.y[i], bounds.z[i] };
					for (const std::uint32_t nodeFlags : { 0u, Portals::kPortalNodeAlwaysDraw, Portals::kPortalNodePreprocessed, Portals::kPortalNodePreprocessed | Portals::kPortalNodeNotVisible }) {
						const int model = PortalModel::Visible(words, p, c, bounds.r[i], nodeFlags).visible;
						CHECK(Portals::PortalTestCpu(words, p, c, bounds.r[i], nodeFlags) == model);
						if (!nodeFlags)
							expected[i] = model;
					}
					if (p < 3) {
						const auto compiled = PortalBytecode::Lower<PortalModel::Op>(std::span<const PortalModel::Op>(programs[p].ops), 0, programs[p].freePlane);
						CHECK(Portals::PortalProgramWalk(words, 0, p, c, bounds.r[i]) == PortalBytecode::Run<PortalModel::PlaneSet>(compiled, sets, c, bounds.r[i]));
					}
					++(expected[i] == 1 ? visible : culled);
				}
				for (const Level level : { Level::Sse, Level::Avx2, Level::Avx512 }) {
					if (level > a_most)
						continue;
					s_level = level;
					std::vector<std::uint8_t> rejected(bounds.x.size(), 0xCD);
					Portals::PortalTestCpuBatch(words, p, bounds.x.data(), bounds.y.data(), bounds.z.data(), bounds.r.data(), bounds.lanes.data(),
						static_cast<std::uint32_t>(bounds.lanes.size()), rejected.data());
					std::size_t next = 0;
					for (std::size_t i = 0; i < bounds.x.size(); ++i) {
						const bool asked = next < bounds.lanes.size() && bounds.lanes[next] == i;
						next += asked ? 1 : 0;
						CHECK(rejected[i] == (asked ? (expected[i] == 1 ? 0u : 1u) : 0xCDu));
					}
				}
			}
		}
		CHECK(visible > 1000 && culled > 1000);
	}
}

int main()
{
	const Level most = org::cpu::Supported();
	CompareForms(300, most);
	std::printf("The portal programs' forms agree, with the batch up to %s\n", org::cpu::NameOf(most));
}
