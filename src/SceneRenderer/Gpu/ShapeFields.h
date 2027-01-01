#pragma once

// One field list per recorded shape, read by the comparison, the remake key and the development audit, so none can miss a field.

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

namespace SceneRenderer
{
	enum class FieldUse
	{
		Compared,   // equal by its own ==, and mixed into the remake key
		Contents,   // a table behind a pointer, compared by value: a revision makes it anew, mostly with the same contents
		Versioned,  // compared, but the key mixes the KeyOnly version that moves with it
		KeyOnly,    // in the key alone: a new version with the same handles records the same
		Implied,    // not compared, because a compared field implies it. The audit checks that
		Ignored
	};

	/** @brief It refers to the shape, so it must not outlive it. */
	template <FieldUse Use, class T>
	struct ShapeField
	{
		const char* name;
		const T& value;
	};

	template <FieldUse Use = FieldUse::Compared, class T>
	constexpr ShapeField<Use, T> FieldOf(const char* a_name, const T& a_value)
	{
		return { a_name, a_value };
	}

	template <class T>
	concept HasShapeFields = requires(const T& a_value) { a_value.Fields(); };

	template <class T>
	bool SameContents(const std::shared_ptr<T>& a_left, const std::shared_ptr<T>& a_right)
	{
		return a_left == a_right || (a_left && a_right && *a_left == *a_right);
	}
	template <class T, std::size_t N>
	bool SameContents(const std::array<T, N>& a_left, const std::array<T, N>& a_right)
	{
		for (std::size_t i = 0; i < N; ++i)
			if (!SameContents(a_left[i], a_right[i]))
				return false;
		return true;
	}

	template <class T>
	bool SameValue(const T& a_left, const T& a_right)
	{
		return a_left == a_right;
	}
	template <class T>
	bool SameValue(const std::span<T>& a_left, const std::span<T>& a_right)
	{
		return std::ranges::equal(a_left, a_right);
	}
	// The same object, alive or not.
	template <class T>
	bool SameValue(const std::weak_ptr<T>& a_left, const std::weak_ptr<T>& a_right)
	{
		return !a_left.owner_before(a_right) && !a_right.owner_before(a_left);
	}

	/** @brief The first field in which two shapes differ, or null. With a_implied, the implied fields too. */
	template <class Shape>
	const char* DifferingField(const Shape& a_left, const Shape& a_right, bool a_implied = false)
	{
		const char* found = nullptr;
		const auto same = [&]<FieldUse Use, class T>(const ShapeField<Use, T>& a_a, const ShapeField<Use, T>& a_b) {
			if constexpr (Use == FieldUse::KeyOnly || Use == FieldUse::Ignored)
				return true;
			else {
				if constexpr (Use == FieldUse::Implied)
					if (!a_implied)
						return true;
				if constexpr (HasShapeFields<T>) {
					found = DifferingField(a_a.value, a_b.value, a_implied);
					return !found;
				} else {
					bool equal;
					if constexpr (Use == FieldUse::Contents)
						equal = SameContents(a_a.value, a_b.value);
					else
						equal = SameValue(a_a.value, a_b.value);
					if (!equal)
						found = a_a.name;
					return equal;
				}
			}
		};
		const auto left = a_left.Fields();
		const auto right = a_right.Fields();
		[&]<std::size_t... I>(std::index_sequence<I...>) {
			(void)(same(std::get<I>(left), std::get<I>(right)) && ...);
		}(std::make_index_sequence<std::tuple_size_v<std::remove_const_t<decltype(left)>>>{});
		return found;
	}
}
