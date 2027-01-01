#pragma once

#include <Windows.h>

/** @brief When the cursor gate confines the cursor to the game's window. No Windows state is read or changed here. */
namespace Input::CursorClip
{
	enum class Action
	{
		Keep,
		Forget,  // the clip in place is another caller's, so not ours to release
		Take,
		Release,
	};

	struct Held
	{
		bool held = false;
		RECT asked{};  // the client area it asked for
		RECT taken{};  // what Windows made of it: only the part on the desktop
	};

	struct Facts
	{
		bool wanted = false;  // the game has the focus and hides the cursor, or CS's menu shows it
		bool buttonDown = false;
		RECT client{};  // the window's client area on the screen
		RECT clip{};
		POINT cursor{};
	};

	/**
	 * @brief Windows and other programs can drop a clip without a message. It is taken again only once the cursor has left the window, so a program that
	 * keeps setting its own is not fought at every check. A clip inside the window keeps the cursor in as well and stays.
	 */
	inline Action Decide(const Held& a_held, const Facts& a_facts)
	{
		const bool ours = a_held.held && EqualRect(&a_facts.clip, &a_held.taken);
		if (!a_facts.wanted)
			return ours ? Action::Release : a_held.held ? Action::Forget :
			                                              Action::Keep;
		const bool current = a_held.held && EqualRect(&a_facts.client, &a_held.asked);
		if (ours && current)
			return Action::Keep;
		RECT common{};
		if (!ours && IntersectRect(&common, &a_facts.clip, &a_facts.client) && EqualRect(&common, &a_facts.clip))
			return a_held.held ? Action::Forget : Action::Keep;
		const bool inside = PtInRect(&a_facts.client, a_facts.cursor);
		if (current && inside)
			return Action::Keep;
		// The click that activates the window can be on its title bar or its close button, and pulling the cursor away would undo it.
		if (!inside && a_facts.buttonDown)
			return Action::Keep;
		return Action::Take;
	}
}
