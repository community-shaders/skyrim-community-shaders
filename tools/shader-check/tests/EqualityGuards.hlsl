// The equality guard cases of run_tests.py. Each block is one compute shader's body, built with its name as the define. The comment
// after the #if says what shader-check must report: `error`, `related` (only with --related) or `none`, then what AMD's RDNA2 compiler
// does with it: `wrong`, `right`, or `loop` for a body with a loop, whose output is not checked (driver-oracle.cpp never runs one).
// `error, right` is code the check stops although that driver got it right: a small change to it fails.

[[vk::binding(0, 0)]] ByteAddressBuffer In;
[[vk::binding(1, 0)]] RWByteAddressBuffer Out;

struct Constants
{
	uint zero, one, limit, none;
};
[[vk::push_constant]] Constants pc;

#define EMIT(x) Out.Store4(o, uint4(x, a * 3 + 7, b * 5 + 1, c + d))

[numthreads(64, 1, 1)] void main(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
	const uint i = group.x * 64 + thread;
	const uint row = i * 16;
	const uint a = In.Load(row), b = In.Load(row + 4), c = In.Load(row + 8), d = In.Load(row + 12);
	const uint o = i * 16;

	// Forms that fail.
#if defined(TWO_NULLS)  // error, wrong
	if (a == 0 || b == 0)
		return;
	EMIT(a + b);
#elif defined(SENTINEL_THEN_BOUND)         // error, wrong
	if (a == 0xFFFFFFFFu || a >= pc.limit)
		return;
	EMIT(a + b);
#elif defined(NULL_THEN_BOUND_OF_ANOTHER)  // error, wrong
	if (a == 0 || b >= pc.limit)
		return;
	EMIT(a + b);
#elif defined(TWO_VALUES_OF_ONE)           // error, wrong
	if (a == 0 || a == 1)
		return;
	EMIT(a + b);
#elif defined(BRANCH_ATTRIBUTE)            // error, wrong
	[branch] if (a == 0 || b == 0) return;
	EMIT(a + b);
#elif defined(ELSE_BODY)                   // error, wrong
	if (a == 0 || b == 0) {
		Out.Store(o + 12, c);
	} else {
		EMIT(a + b);
	}
#elif defined(TERNARY)                     // error, wrong
	Out.Store(o, (a == 0 || b == 0) ? 0 : a * 3 + c);
#elif defined(NOT_A_FLAG)                  // error, wrong
	const bool ready = a > 5;
	if (!ready || b == 0)
		return;
	Out.Store(o, ready ? b : 99);
#elif defined(BOUND_TESTED_AGAIN)          // error, wrong
	if (a >= 20 || b == 0)
		return;
	Out.Store(o, a < 20 ? b : 99);
#elif defined(TESTED_AGAIN)                // error, wrong
	if (a == 0 || b == 0)
		return;
	if (a != 0)
		Out.Store(o, 8);
#elif defined(MASKED)                      // error, wrong
	if ((a & 3) == 0 || b == 0)
		return;
	Out.Store(o, (a & 3) * 9 + b);
#elif defined(LOADED_AGAIN)                // error, wrong
	if (In.Load(row) == 0 || b == 0)
		return;
	Out.Store(o, In.Load(row) * 3 + b);
#elif defined(AS_ADDRESS)                  // error, wrong
	if (a == 0 || b == 0)
		return;
	Out.Store(o, In.Load((a & 0xFF) * 4));
#elif defined(AFTER_ANOTHER_BRANCH)        // error, wrong
	if (a == 0 || b == 0)
		return;
	if (c > 3)
		Out.Store(o, In.Load(row + 12) + 1);
	Out.Store(o + 4, a * 7);
#elif defined(OR_OF_AND)                   // error, wrong
	if (a == 0 || (b == 0 && c == 0))
		return;
	EMIT(a + b);
#elif defined(OR_OF_OR)                    // error, wrong
	if (a == 0 || (b == 0 || c == 0))
		return;
	EMIT(a + b + c);
#elif defined(FLAG_VARIABLE)               // error, wrong
	bool skip = true;
	if (a != 0)
		skip = b == 0;
	if (skip)
		return;
	EMIT(a + b);
#elif defined(INTEGER_FLAG)                // error, wrong
	uint skip = 1;
	if (a != 0)
		skip = c & 1;
	if (skip)
		return;
	EMIT(a + b);
#elif defined(GRASS_INDICES)               // error, loop
	if (a == 0 || b == 0xFFFFFFFFu)
		return;
	const uint words = (a + 1) / 2;
	[loop] for (uint word = 0; word < min(words, 4); ++word)
		Out.Store(o + word * 4, b * 2 + word);
#elif defined(CONTINUE)                    // error, loop
	uint sum = 0;
	for (uint k = 0; k < 4; ++k) {
		const uint v = In.Load(row + k * 4), w = In.Load(row + 64 + k * 4);
		if (v == 0 || w == 0)
			continue;
		sum += v * 3 + w;
	}
	EMIT(sum);
#elif defined(BREAK)                       // error, loop
	uint sum = 0;
	for (uint k = 0; k < 4; ++k) {
		const uint v = In.Load(row + k * 4), w = In.Load(row + 64 + k * 4);
		if (v == 0 || w == 0)
			break;
		sum += v * 3 + w;
	}
	EMIT(sum);
#elif defined(OPCODE_PAIR)                 // error, wrong
	// PortalProgramRun: the operation is tested again in the else branch.
	if (a == 2 || a == 3)
		Out.Store(o, b);
	else
		Out.Store(o, a == 7 ? c : d);

	// Forms that came out right by chance.
#elif defined(FLAG_WITH_WORK)              // error, right
	// It fails when the module lists the else block first, which other DXC builds and flags do.
	bool skip = true;
	if (a != 0)
		skip = b == 0;
	else if (c > 2)
		Out.Store(o + 12, c);
	if (skip)
		return;
	Out.Store2(o, uint2(a * 3, b));
#elif defined(WIDE_INTEGER)                // error, right
	const uint64_t v = uint64_t(a) << 8;
	if (v == 0 || b == 0)
		return;
	Out.Store2(o, uint2(uint(v), uint(v >> 32)) + b);
#elif defined(COPIED_ROW)                  // error, right
	const uint2 r = In.Load2(row);
	if (r.x == 0 || c == 0)
		return;
	Out.Store2(o, r);

	// Rewrites.
#elif defined(MIN_COMPARE)                 // none, right
	if (min(a, b) == 0u)
		return;
	EMIT(a + b);
#elif defined(ONE_BOUND)                   // none, right
	if (a >= pc.limit)
		return;
	EMIT(a + b);
#elif defined(BIT_TEST)                    // none, right
	if (((1u << (a & 31)) & 0xC) != 0)
		Out.Store(o, b);
	else
		Out.Store(o, a == 7 ? c : d);
#elif defined(SELECTED_COUNT)              // none, loop
	const uint count = select(and(a != 0, b != 0), c & 3, 0u);
	for (uint k = 0; k < count; ++k)
		Out.Store(o + k * 4, a + b + k);
#elif defined(XOR_COUNTDOWN)               // none, loop
	uint sum = 0;
	[loop] for (uint k = 0; k < 8; ++k)
	{
		if (min(k ^ (a & 7), 7u - k) == 0u) {
			sum = k + b;
			break;
		}
	}
	EMIT(sum);

	// Harmless guards.
#elif defined(UNUSED_AFTER)                // none, right
	if (a == 0 || b == 0)
		return;
	Out.Store(o, c + d);
#elif defined(ONLY_SECOND_USED)            // none, right
	if (a == 0 || b == 0)
		return;
	Out.Store(o, b * 5);
#elif defined(DERIVED_BEFORE)              // none, right
	const uint x = a * 3 + 7;
	if (a == 0 || b == 0)
		return;
	Out.Store(o, x + b);
#elif defined(USED_ONLY_INSIDE)            // none, right
	if (a == 0 || b == 0)
		EMIT(a + b);
#elif defined(USED_AFTER_BOTH)             // none, right
	uint r = 5;
	if (a == 0 || b == 0)
		r = c * 9;
	EMIT(a + r);
#elif defined(ONE_TEST)                    // none, right
	if (a == 0)
		return;
	EMIT(a + b);
#elif defined(TWO_IFS)                     // none, right
	if (a == 0)
		return;
	if (b == 0)
		return;
	EMIT(a + b);
#elif defined(TWO_BOUNDS)                  // none, right
	if (a >= pc.limit || b >= pc.limit)
		return;
	EMIT(a + b);
#elif defined(BOUND_FIRST)                 // none, right
	if (b >= pc.limit || a == 0)
		return;
	EMIT(a + b);
#elif defined(TWO_VARIABLES)               // none, right
	if (a == c || b == d)
		return;
	EMIT(a + b);

	// The forms AGENTS.md also forbids. None failed.
#elif defined(THREE_TESTS)                 // none, right
	if (a == 0 || b == 0 || c == 0)
		return;
	EMIT(a + b + c);
#elif defined(DE_MORGAN)                   // related, right
	if (!(a != 0 && b != 0))
		return;
	EMIT(a + b);
#elif defined(AND_BODY)                    // related, right
	if (a != 0 && b != 0) {
		EMIT(a + b);
	}
#elif defined(BITWISE_OR)                  // related, right
	if (or (a == 0, b == 0))
		return;
	EMIT(a + b);
#elif defined(ANY_ZERO)                    // related, right
	if (any(uint2(a, b) == 0))
		return;
	EMIT(a + b);

	// Annotations.
#elif defined(ALLOWED)                     // allowed, wrong
	// shader-check: allow equality-guard: a test of the annotation
	if (a == 0 || b == 0)
		return;
	EMIT(a + b);
#elif defined(ALLOWED_WITHOUT_REASON)      // error, wrong
	// shader-check: allow equality-guard:
	if (a == 0 || b == 0)
		return;
	EMIT(a + b);
#elif defined(ALLOWED_OTHER_HAZARD)        // error, wrong
	// shader-check: allow nonuniform-store: not this one
	if (a == 0 || b == 0)
		return;
	EMIT(a + b);
#endif
}
