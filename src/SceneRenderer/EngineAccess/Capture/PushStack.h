#pragma once

// Captures that must reach the scene work no later than the event that needs them. No engine types: the CPU tests compile it.

#include <Render/Runtime/PushStack.h>

namespace SceneRenderer
{
	/**
	 * @brief Values pushed by any thread, for one consumer. A push that has returned is seen by every later Drain, whatever the other
	 * threads are doing. So a thread that pushes a value here and then an event on SceneTracker's stack is sure that the pass which takes
	 * the event and then drains this finds the value.
	 *
	 * Lives as long as the process: what is left at its end is not destroyed, because nothing may release engine objects then.
	 */
	template <class T>
	using PushStack = org::runtime::PushStack<T, org::runtime::QueueTeardown::Leak>;
}
