#pragma once

#include <optional>
#include <tuple>

namespace Util
{
	/// Remembers a set of values and tells whether a new set differs from them.
	///
	/// The live values are compared element by element with ==, against copies of the values last set, so nothing is
	/// built or serialized when nothing changed. A stored type may differ from its live type: it is constructed from it,
	/// and an == between the two decides (a subset of a struct's fields, a std::string for a std::string_view).
	template <class... Stored>
	class ChangeKey
	{
	public:
		/// Whether a key was set and equals these values.
		template <class... Live>
			requires(sizeof...(Live) == sizeof...(Stored))
		[[nodiscard]] bool Matches(const Live&... a_values) const
		{
			return last && *last == std::tie(a_values...);
		}

		/// Stores these values as the key.
		template <class... Live>
			requires(sizeof...(Live) == sizeof...(Stored))
		void Set(const Live&... a_values)
		{
			last.emplace(a_values...);
		}

		/// Stores these values when they differ from the key; returns whether they did (always on the first call).
		template <class... Live>
			requires(sizeof...(Live) == sizeof...(Stored))
		bool Update(const Live&... a_values)
		{
			if (Matches(a_values...))
				return false;
			Set(a_values...);
			return true;
		}

		/// Forgets the key, so the next Update reports a change.
		void Reset() { last.reset(); }

	private:
		std::optional<std::tuple<Stored...>> last;
	};
}
