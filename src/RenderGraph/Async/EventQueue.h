#pragma once

#include <Render/Runtime/EventQueue.h>

namespace RenderGraph::Frame
{
	/** @brief Events the engine's hooks push from any thread, for one consumer. Never cleaned up: nothing may release engine objects while
	*  the process ends. */
	template <class T, std::size_t Capacity = 4096>
	using EventQueue = org::runtime::EventQueue<T, Capacity, org::runtime::QueueTeardown::Leak>;
}
