#pragma once

#include <utility>

namespace RenderGraph::Engine::Scaleform
{
	/**
	 * @brief A menu whose call is made later in the same frame. A UI message in between may close and destroy it, so Take gives it only
	 * while it is on the UI's stack. A reference here could be the last one and run the destructor late: BookMenu's clears the text and the
	 * light scheme that the next book has set by then.
	 */
	class DueMenu
	{
	public:
		void Set(const void* a_menu)
		{
			menu = a_menu;
			type = TypeOf(a_menu);
		}

		explicit operator bool() const { return menu != nullptr; }

		/**
		 * @brief The named menu if a_stack still has it, else null, and forgets it. No thread may change the stack until the call is done.
		 * A menu of another type at the same address is a new one. One of the same type takes the same call.
		 */
		template <class Stack>
		void* Take(const Stack& a_stack)
		{
			const auto* named = std::exchange(menu, nullptr);
			if (!named)
				return nullptr;
			for (const auto& held : a_stack)
				if (void* open = held.get(); open == named && TypeOf(open) == type)
					return open;
			return nullptr;
		}

	private:
		/** @brief The object's vtable. */
		static const void* TypeOf(const void* a_menu) { return *static_cast<const void* const*>(a_menu); }

		const void* menu = nullptr;  // compared, never followed
		const void* type = nullptr;
	};
}
