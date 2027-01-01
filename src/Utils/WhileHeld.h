#pragma once

// Scopes that also end when a structured exception (an access violation) passes through them and somebody above catches it. With /EHsc no
// destructor runs then. No engine types: the CPU tests compile it.

#include <cstddef>
#include <excpt.h>
#include <memory>
#include <new>
#include <type_traits>

namespace Util
{
	struct Nothing
	{
		void operator()() const noexcept {}
	};

	namespace Detail
	{
		// Neither may be inlined. Clang's __try catches only faults inside a call, and what they call has destructors, which a function with
		// __try can't hold.
		template <class Body>
		__declspec(noinline) void CallBody(Body& a_body)
		{
			a_body();
		}
		template <class End>
		__declspec(noinline) void CallEnd(End& a_end, bool a_abnormal)
		{
			a_end(a_abnormal);
		}
		template <class Body, class End>
		__declspec(noinline) void Run(Body& a_body, End& a_end)
		{
			__try {
				CallBody(a_body);
			} __finally {
				CallEnd(a_end, _abnormal_termination() != 0);
			}
		}
	}

	/**
	 * @brief a_body(), then a_end(abnormal) on every way out. abnormal: an exception ends the body, and a_end runs once somebody catches it.
	 * What the body had on its stack is not destroyed then, so its references stay taken.
	 */
	template <class Body, class End>
	void RunToEnd(Body&& a_body, End&& a_end)
	{
		Detail::Run(a_body, a_end);
	}

	/**
	 * @brief a_body(held) with what a_make() returns, which is destroyed on every way out. a_abandoned() runs after that when an exception
	 * ended the body. For a hold, a lock or a pin that is open while engine memory is read.
	 */
	template <class Make, class Body, class Abandoned = Nothing>
	void WhileHeld(Make&& a_make, Body&& a_body, Abandoned&& a_abandoned = {})
	{
		using Held = std::invoke_result_t<Make&>;
		// No local of its type: a C++ exception would then destroy it a second time.
		alignas(Held) std::byte place[sizeof(Held)];
		auto* const held = ::new (static_cast<void*>(place)) Held(a_make());
		RunToEnd([&] { a_body(*held); },
			[&](bool a_abnormal) {
				std::destroy_at(held);
				if (a_abnormal)
					a_abandoned();
			});
	}
}
