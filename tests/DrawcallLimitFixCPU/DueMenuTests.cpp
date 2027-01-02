// A menu's call that is made later in the frame goes to a menu that is still open, never to one closed in between (DueMenu).
#include "Check.h"
#include "EnginePorts/Scaleform/DueMenu.h"

#include <memory>
#include <new>
#include <vector>

namespace
{
	using RenderGraph::Engine::Scaleform::DueMenu;

	struct Menu
	{
		virtual ~Menu() = default;
	};
	struct Book : Menu
	{
		~Book() override { ++closed; }
		static inline int closed = 0;
	};
	struct Other : Menu
	{};
	using Stack = std::vector<std::shared_ptr<Menu>>;

	/** @brief A menu made at a_place, as the heap gives a new menu the address of a closed one. */
	template <class T>
	std::shared_ptr<Menu> MadeAt(void* a_place)
	{
		return { new (a_place) T, [](Menu* a_menu) { a_menu->~Menu(); } };
	}
}

int main()
{
	alignas(std::max_align_t) std::byte place[sizeof(Book) + sizeof(Other)];
	Stack stack{ std::make_shared<Other>(), MadeAt<Book>(place) };
	DueMenu due;
	Require(!due && !due.Take(stack), "nothing is due at first");

	due.Set(stack[1].get());
	Require(static_cast<bool>(due), "a named menu is due");
	Require(due.Take(stack) == stack[1].get(), "an open menu gets its call");
	Require(!due && !due.Take(stack), "it gets it once");

	due.Set(stack[1].get());
	stack.pop_back();
	Require(Book::closed == 1, "a menu that is due is destroyed when the UI closes it");
	Require(!due.Take(stack) && !due, "a closed menu gets no call");

	stack.push_back(MadeAt<Book>(place));
	due.Set(stack[1].get());
	stack.pop_back();
	stack.push_back(MadeAt<Other>(place));
	Require(!due.Take(stack), "another menu at the same address gets no call");
}
