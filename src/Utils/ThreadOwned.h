#pragma once

#include "Utils/ThreadSide.h"

#include <cstdint>
#include <source_location>
#include <string_view>
#include <utility>

namespace ThreadSide
{
	/** @brief The sides of native's split frame. */
	enum class Side : std::uint8_t
	{
		Game,
		Render,
	};

	/**
	* @brief A value one side of native's split frame owns, reached only through Get, which checks the caller (ExpectRender,
	* ExpectGame: an error in the log, once per call site). What the other side or a recording worker needs of it is handed over as an
	* immutable value, not read here. In a release build Get is a plain access.
	*/
	template <Side kSide, class T>
	class OwnedBy
	{
	public:
		/** @brief a_what names the value in the log and must be a literal. a_initial makes the value. */
		template <class... Initial>
		explicit OwnedBy([[maybe_unused]] const char* a_what, Initial&&... a_initial) :
#ifndef CS_RELEASE_PROFILE
			what(a_what),
#endif
			value(std::forward<Initial>(a_initial)...)
		{}
		OwnedBy(const OwnedBy&) = delete;
		OwnedBy& operator=(const OwnedBy&) = delete;

		/** @brief The value, for its owner's thread. */
		T& Get([[maybe_unused]] std::source_location a_where = std::source_location::current())
		{
#ifndef CS_RELEASE_PROFILE
			if constexpr (kSide == Side::Render)
				ExpectRender(what, a_where);
			else
				ExpectGame(what, a_where);
#endif
			return value;
		}

	private:
#ifndef CS_RELEASE_PROFILE
		const char* what;
#endif
		T value;
	};
}
