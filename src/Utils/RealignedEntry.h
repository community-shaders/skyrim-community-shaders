#pragma once

// An entry point for callers with a misaligned stack, as some plugins' hand-written hook stubs have. The x64 ABI wants rsp at a multiple of
// 16 at a call, and compiled code that spills xmm registers faults otherwise. The system's functions mostly tolerate such a caller.

#include <intrin.h>

namespace Util
{
	/**
	 * @brief Entry has Body's signature without its first parameter. It aligns the stack and calls Body, whose first parameter is the
	 * return address into the caller: _ReturnAddress() in Body would name Entry.
	 *
	 * force_align_arg_pointer does not work on Body itself: a function that saves xmm registers saves them before it aligns the stack.
	 * So Entry holds no locals, nothing with a destructor and no code but the call, which is neither inlined nor a jump.
	 */
	template <auto Body>
	struct RealignedEntry;

	template <class R, class... A, R (*Body)(void*, A...)>
	struct RealignedEntry<Body>
	{
		__declspec(noinline) __attribute__((force_align_arg_pointer, disable_tail_calls)) static R Entry(A... a_arguments)
		{
			[[clang::noinline]] return Body(_ReturnAddress(), a_arguments...);
		}
	};

	template <auto Body>
	inline constexpr auto kRealigned = &RealignedEntry<Body>::Entry;
}
