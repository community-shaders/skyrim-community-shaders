// Input::CursorClip::Decide on made-up desktops: two 1920x1080 screens side by side, the game on the left one.

#include "Input/CursorClip.h"

#include <cstdio>

using namespace Input::CursorClip;

namespace
{
	constexpr RECT kDesktop{ 0, 0, 3840, 1080 };
	constexpr RECT kGame{ 0, 0, 1920, 1080 };
	constexpr POINT kInside{ 900, 500 }, kOutside{ 2500, 500 };

	int g_failures = 0;

	void Expect(Action a_expected, const Held& a_held, const Facts& a_facts, const char* a_what)
	{
		if (const auto got = Decide(a_held, a_facts); got != a_expected) {
			std::fprintf(stderr, "FAILED: %s: got %d, expected %d\n", a_what, static_cast<int>(got), static_cast<int>(a_expected));
			++g_failures;
		}
	}
}

int main()
{
	const Held none{}, held{ true, kGame, kGame };
	Expect(Action::Take, none, { true, false, kGame, kDesktop, kInside }, "the game gains the focus");
	Expect(Action::Take, none, { true, false, kGame, kDesktop, kOutside }, "it gains the focus with the cursor on the other screen");
	Expect(Action::Keep, held, { true, false, kGame, kGame, kInside }, "the clip is in place");
	Expect(Action::Release, held, { false, false, {}, kGame, kInside }, "the focus leaves");
	Expect(Action::Keep, none, { false, false, {}, kDesktop, kOutside }, "nothing is wanted or held");

	Expect(Action::Keep, held, { true, false, kGame, kDesktop, kInside }, "another program freed the cursor, which is still inside");
	Expect(Action::Take, held, { true, false, kGame, kDesktop, kOutside }, "it was freed and left the window");
	Expect(Action::Forget, held, { false, false, {}, kDesktop, kInside }, "it was freed, then the focus leaves");

	Expect(Action::Keep, none, { true, false, kGame, kGame, kInside }, "a mod already confines it to the window");
	Expect(Action::Forget, held, { true, false, kGame, { 100, 100, 200, 200 }, { 150, 150 } }, "a mod confines it to a part of the window");

	Expect(Action::Keep, none, { true, true, { 100, 100, 900, 700 }, kDesktop, { 880, 90 } }, "a click on the title bar activates the window");
	Expect(Action::Take, none, { true, false, { 100, 100, 900, 700 }, kDesktop, { 880, 90 } }, "its button is up again");

	const Held smaller{ true, { 0, 0, 800, 600 }, { 0, 0, 800, 600 } };
	Expect(Action::Take, smaller, { true, false, kGame, { 0, 0, 800, 600 }, { 400, 300 } }, "the window grew");
	const RECT across{ -200, 0, 1720, 1080 }, visible{ 0, 0, 1720, 1080 };
	Expect(Action::Keep, { true, across, visible }, { true, false, across, visible, kInside }, "the window is partly off the desktop");

	if (g_failures)
		return 1;
	std::puts("CursorClipTests: success");
	return 0;
}
