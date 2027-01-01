#pragma once

// The checks of these tests. Check counts a failure and goes on, and main returns whether there were any. Require and CHECK end the test.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

inline std::atomic<int> failures = 0;
inline std::string g_case;  // what runs now, for Require's message

inline void Check(bool a_ok, std::string_view a_what)
{
	if (!a_ok) {
		std::printf("FAILED: %.*s\n", static_cast<int>(a_what.size()), a_what.data());
		++failures;
	}
}

inline void Require(bool a_holds, const char* a_what)
{
	if (a_holds)
		return;
	std::fprintf(stderr, "FAILED: %s%s%s\n", a_what, g_case.empty() ? "" : ", in case: ", g_case.c_str());
	std::fflush(stderr);
	std::abort();
}

#define CHECK(a_condition)                                                \
	do {                                                                  \
		if (!(a_condition)) {                                             \
			std::printf("%s:%d: %s\n", __FILE__, __LINE__, #a_condition); \
			std::exit(1);                                                 \
		}                                                                 \
	} while (false)
