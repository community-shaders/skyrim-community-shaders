#include "Check.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/StrictGateWords.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <random>

namespace
{
	using namespace DCLF::PortalBytecode;
	struct Op
	{
		std::uint32_t word = 0, yes = 0, no = 0;
	};
	struct Set
	{
		std::array<std::array<float, 4>, 6> plane{};
		std::uint32_t mask = 0;
	};

	// The engine's way: the stream read one record at a time. The lowered programs are checked against it.
	bool OneByOne(std::span<const Op> ops, std::span<const Set> sets, const float c[3], float r)
	{
		std::uint32_t pc = 0;
		for (std::size_t step = 0; step <= ops.size(); ++step) {
			const auto& op = ops[pc];
			if (op.word == kAccept || op.word == kReject)
				return op.word == kAccept;
			const auto& set = sets[ops[pc + 1].word];
			bool result = op.word == kPortal;
			if (set.mask) {
				std::uint32_t p = 0;
				for (; p < 6; ++p) {
					if (!(set.mask & (1u << p)))
						continue;
					const auto& n = set.plane[p];
					const float d = ((n[1] * c[1] + n[0] * c[0]) + n[2] * c[2]) - n[3];
					if (d <= -r || (op.word == kOccluder && d < r))
						break;
				}
				result = op.word == kPortal ? p == 6 : p != 6;
			}
			pc = result ? op.yes : op.no;
		}
		CHECK(false);
		return false;
	}

	bool Rejects(const std::function<void()>& a_call)
	{
		try {
			a_call();
		} catch (const std::logic_error&) {
			return true;
		}
		return false;
	}

	void Differential()
	{
		std::mt19937 random(0x504F5254);
		std::uniform_real_distribution<float> value(-10.0f, 10.0f);
		for (unsigned trial = 0; trial < 200; ++trial) {
			const std::uint32_t n = 1 + random() % 80;
			std::vector<Op> ops(2 * n + 3);
			std::vector<Set> sets(n);
			for (std::uint32_t i = 0; i < n; ++i) {
				const auto target = [&] {
					const auto j = i + 1 + random() % (n - i + 1);
					return j < n ? 2 * j : 2 * n + (j - n);
				};
				ops[2 * i] = { random() & 1 ? kPortal : kOccluder, target(), target() };
				ops[2 * i + 1].word = i;
				sets[i].mask = random() & 63;
				for (auto& plane : sets[i].plane)
					for (auto& x : plane)
						x = value(random);
			}
			ops[2 * n].word = kAccept;
			ops[2 * n + 1].word = kReject;
			// An unreachable malformed instruction must not enter the executable program.
			ops[2 * n + 2].word = 123;
			const auto compact = Lower<Op>(ops, 0, n);
			for (std::uint32_t i = 0; i < compact.instructions.size(); ++i) {
				const auto& op = compact.instructions[i];
				if (op.kind == kPortal || op.kind == kOccluder)
					CHECK(op.yes > i && op.no > i);
			}
			for (unsigned q = 0; q < 200; ++q) {
				const float c[]{ value(random), value(random), value(random) };
				const float r = std::abs(value(random));
				const auto expected = OneByOne(ops, sets, c, r);
				CHECK(expected == Run<Set>(compact, sets, c, r));
				CHECK(expected == Run<Set>(compact, sets, c, r, true));
			}
		}
	}

	void Boundaries()
	{
		Set set;
		set.plane[0] = { 1, 0, 0, 0 };
		for (auto kind : { kPortal, kOccluder }) {
			std::vector<Op> ops{ { kind, 2, 3 }, { 0 }, { kAccept }, { kReject } };
			const auto compact = Lower<Op>(ops, 0, 1);
			for (auto mask : { 0u, 1u, 63u }) {
				set.mask = mask;
				for (float x : { -1.0f, std::nextafter(-1.0f, 0.0f), 0.0f, std::nextafter(1.0f, 0.0f), 1.0f,
						 std::numeric_limits<float>::quiet_NaN() }) {
					const float c[]{ x, 0, 0 };
					for (float r : { 0.0f, 1.0f }) {
						const auto expected = OneByOne(ops, std::span(&set, 1), c, r);
						CHECK(expected == Run<Set>(compact, std::span(&set, 1), c, r));
						CHECK(expected == Run<Set>(compact, std::span(&set, 1), c, r, true));
					}
				}
			}
		}
	}

	void Validation()
	{
		const auto invalid = [](std::vector<Op> ops, std::uint32_t sets) {
			CHECK(Rejects([&] { (void)Lower<Op>(ops, 0, sets); }));
		};
		invalid({}, 0);
		invalid({ { kPortal, 0, 2 }, { 0 }, { kReject } }, 1);
		invalid({ { kPortal, 9, 2 }, { 0 }, { kReject } }, 1);
		invalid({ { kPortal, 1, 2 }, { 2 }, { kAccept } }, 3);
		invalid({ { kPortal, 2, 2 }, { 1 }, { kReject } }, 1);
		invalid({ { 4 } }, 0);
		std::vector<Op> deep(2 * 1024 + 1);
		for (std::uint32_t i = 0; i < 1024; ++i)
			deep[2 * i] = { kPortal, 2 * i + 2, 2 * i + 2 };
		deep.back().word = kAccept;
		const auto compact = Lower<Op>(deep, 0, 1);
		CHECK(compact.maxSteps == 1025);
		const Set empty;
		const float c[]{ 0, 0, 0 };
		CHECK(Run<Set>(compact, std::span(&empty, 1), c, 1));
		// A rejected stream's published replacement accepts every bound, in both traversals, without plane sets.
		const auto accept = AcceptAll();
		CHECK(accept.instructions.size() == 1 && accept.maxSteps == 1);
		CHECK(Run<Set>(accept, {}, c, 1) && Run<Set>(accept, {}, c, 0, true));
	}

	void GateWords()
	{
		using namespace DCLF::Portals;
		auto first = std::make_shared<Context>(), second = std::make_shared<Context>();
		first->programs = { 1, 2, 3 };
		second->programs = { 4, 5 };
		const std::array<ContextHold, 2> contexts{ first, second };
		const auto words = EncodeStrictGates(3, contexts, [&](std::uint32_t a_gate, const Context& a_context) { return 10 * a_gate + (&a_context == second.get() ? 1 : 0); });
		CHECK((words == std::vector<std::uint32_t>{ 3, 2, 40, 52, 0, 1, 10, 11, 20, 21, 1, 2, 3, 4, 5 }));
		for (std::uint32_t gate = 0; gate < 3; ++gate)
			for (std::uint32_t c = 0; c < 2; ++c)
				CHECK(words[GateVerdictWord(2, gate, c)] == 10 * gate + c);
		for (std::uint32_t c = 0; c < 2; ++c)
			CHECK(std::equal(contexts[c]->programs.begin(), contexts[c]->programs.end(), words.begin() + words[GateProgramsWord(c)] / 4));
	}
}

int main()
{
	GateWords();
	Differential();
	Boundaries();
	Validation();
}
