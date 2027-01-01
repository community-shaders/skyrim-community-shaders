#pragma once

#include <cstdint>
#include <utility>

namespace Util
{
	/** @brief How a question that may have no answer yet came out. */
	enum class Answer : std::uint8_t
	{
		Ready,    // here is the value
		Empty,    // there is nothing to resolve: an empty slot
		Pending,  // on its way
		Failed,   // it went wrong, and is tried again
		Never     // it went wrong for good: asking again changes nothing
	};

	/**
	 * @brief What makes asking again worthwhile: an event or a completion, never a time. A new kind of wait gets its enumerator here
	 * together with the code that raises it.
	 */
	enum class Wake : std::uint8_t
	{
		ContextPublished,  // the render graph is up and can import
		ImportAnswered,    // the import another thread is doing has settled
		WindowInstalled,   // the streamed texture has the window that was asked for
		CopyMade,          // the native copy of another plugin's texture is there (SideTextures)
		RoomLetGo          // another import let go of its descriptor and memory, or a descriptor slot was freed
	};

	/** @brief A Resolved's state without its value, for a log line or a caller's decision. */
	struct Outcome
	{
		Answer answer = Answer::Never;
		Wake wake = Wake::ContextPublished;  // while it Waits
		const char* why = "no reason recorded";

		bool Ready() const { return answer == Answer::Ready; }
		/** @brief Whether asking again later can give a value. */
		bool Waits() const { return answer == Answer::Pending || answer == Answer::Failed; }
	};

	/**
	 * @brief A value, or why there is none. What is still on its way cannot be mistaken for what is empty or broken: a caller only gets
	 * the value through Take, whose outcome it has to look at.
	 */
	template <class T>
	class [[nodiscard]] Resolved
	{
	public:
		static Resolved Ready(T a_value) { return Resolved({ .answer = Answer::Ready, .why = "" }, std::move(a_value)); }
		static Resolved Empty() { return Resolved({ .answer = Answer::Empty, .why = "it is empty" }, T{}); }
		static Resolved Pending(Wake a_wake, const char* a_why) { return Resolved({ Answer::Pending, a_wake, a_why }, T{}); }
		static Resolved Failed(Wake a_wake, const char* a_why) { return Resolved({ Answer::Failed, a_wake, a_why }, T{}); }
		static Resolved Never(const char* a_why) { return Resolved({ .answer = Answer::Never, .why = a_why }, T{}); }

		const Outcome& State() const { return outcome; }

		/** @brief Moves the value into a_out if it is ready. Otherwise a_out stays as it was. */
		[[nodiscard]] Outcome Take(T& a_out)
		{
			if (outcome.Ready())
				a_out = std::move(value);
			return outcome;
		}

	private:
		Resolved(Outcome a_outcome, T a_value) :
			outcome(a_outcome), value(std::move(a_value)) {}

		Outcome outcome;
		T value;
	};
}
