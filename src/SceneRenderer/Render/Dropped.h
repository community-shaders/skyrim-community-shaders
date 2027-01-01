#pragma once

// The one report of engine objects left undrawn. Notes are counted by family and reason, and the first names of each pair are logged.

#include <cstdint>
#include <string_view>

namespace SceneRenderer
{
	/**
	 * @brief Any thread. a_reason must be a fixed phrase without the object's name, since the counters key on it. a_hidden names an object
	 * that nobody misses yet: it is counted apart and is no error.
	 */
	void NoteDropped(std::string_view a_family, std::string_view a_reason, std::string_view a_name, bool a_hidden = false);

	/** @brief What came of an object that a path was given to draw. Returning this keeps a path from leaving an object out in silence. */
	class [[nodiscard]] Placement
	{
	public:
		static Placement Drawn() { return Placement(Kind::Drawn); }
		/** @brief a_wake, an event or a completion, brings it to the path again. */
		static Placement Waits([[maybe_unused]] std::string_view a_wake) { return Placement(Kind::Waits); }
		/** @brief It is hidden, or another family draws it. */
		static Placement NotMissed([[maybe_unused]] std::string_view a_why) { return Placement(Kind::NotMissed); }
		static Placement Dropped(std::string_view a_family, std::string_view a_reason, std::string_view a_name)
		{
			NoteDropped(a_family, a_reason, a_name);
			return Placement(Kind::Dropped);
		}

		bool IsDrawn() const { return kind == Kind::Drawn; }

	private:
		enum class Kind : std::uint8_t
		{
			Drawn,
			Waits,
			NotMissed,
			Dropped
		};
		explicit Placement(Kind a_kind) :
			kind(a_kind) {}
		Kind kind;
	};

	/** @brief For a log line about objects DCLF does not take. */
	constexpr const char* LeftOutPhrase(bool a_plural) { return a_plural ? "are not drawn" : "is not drawn"; }
}
