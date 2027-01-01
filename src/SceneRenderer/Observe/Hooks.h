#pragma once

#include <algorithm>
#include <atomic>
#include <vector>

namespace DCLF::Diagnostics
{
	/**
	 * @brief Turns the observers that were subscribed with it on and off together. One thread at a time sets it. Observers of one event that
	 * have an arm share it.
	 */
	class Arm
	{
	public:
		bool On() const { return on.load(std::memory_order_relaxed); }
		/** @brief A Notify under way on another thread may still reach the observers. */
		void Set(bool a_on)
		{
			on.store(a_on, std::memory_order_release);
			for (auto* event : events)
				event();
		}

		/** @brief Install only, by Subscribe. */
		void Serve(void (*a_rearm)()) { events.push_back(a_rearm); }

	private:
		std::atomic<bool> on{ false };
		std::vector<void (*)()> events;  // each updates its event's armed flag
	};

	/**
	 * @brief Hook points where the main path announces what happened, for parity checks and the compatibility monitor. The main path reaches
	 * diagnostics only through Observe() and these.
	 *
	 * Observers subscribe at Install, before DCLF's threads start, and the registry is read-only after that, so Notify takes no lock. An
	 * observer runs on its Notify's thread and must not change what the main path does. Passes it adds (MainGraphPasses) only read.
	 */
	namespace Detail
	{
		template <class Event>
		struct Observer
		{
			void (*run)(const Event&);
			const Arm* arm;  // null: always on

			bool On() const { return !arm || arm->On(); }
		};
		template <class Event>
		inline std::vector<Observer<Event>> observers;
		template <class Event>
		inline std::atomic<bool> armed{ false };  // an observer is on

		template <class Event>
		void Rearm()
		{
			armed<Event>.store(std::ranges::any_of(observers<Event>, &Observer<Event>::On), std::memory_order_relaxed);
		}
	}

	/** @brief Test this first when the payload is costly to build. */
	template <class Event>
	inline bool Armed()
	{
		return Detail::armed<Event>.load(std::memory_order_relaxed);
	}

	template <class Event>
	inline void Notify(const Event& a_event)
	{
		if (Armed<Event>()) [[unlikely]]
			for (const auto& observer : Detail::observers<Event>)
				if (observer.On())
					observer.run(a_event);
	}

	/** @brief Install only. With an arm the observer runs only while that is on. */
	template <class Event>
	void Subscribe(void (*a_observer)(const Event&), Arm* a_arm = nullptr)
	{
		Detail::observers<Event>.push_back({ a_observer, a_arm });
		if (a_arm)
			a_arm->Serve(&Detail::Rearm<Event>);
		Detail::Rearm<Event>();
	}

	/** @brief A hook point that carries only which point it is. Observers read what they need from the modules. */
	template <auto Point>
	struct On
	{
	};

	/** @brief For example Notify<ScenePoint::MirrorProbePoint>(). */
	template <auto Point>
	inline void Notify()
	{
		Notify(On<Point>{});
	}

	/** @brief Install only. */
	template <auto Point>
	void Subscribe(void (*a_observer)(const On<Point>&))
	{
		Subscribe<On<Point>>(a_observer);
	}
}
