#pragma once

#include "RenderGraph/Frame/Declare.h"

#include <optional>
#include <string>
#include <string_view>

/**
* @brief State that a feature reads from outside CS each frame, as a frame variable. A change is one event, so the next revision carries
* it: a declaration depends on Var() and its key reads Get(a_in), with no Invalidate.
*
* Render thread only. Names must be unique among the objects alive; one made again with a name takes the variable over, with no value.
*/
namespace RenderGraph::Frame
{
	template <class T>
	class Observed
	{
	public:
		/** @brief Its variable is "Observed.<a_name>". */
		explicit Observed(std::string_view a_name)
		{
			auto name = "Observed." + std::string(a_name);
			auto& store = Vars::Store();
			variable.index = store.Find(name);
			if (variable)
				store.Set(variable, std::optional<T>{});
			else
				variable = store.Declare(std::move(name), std::optional<T>{});
		}

		Observed(const Observed&) = delete;
		Observed& operator=(const Observed&) = delete;

		/** @brief Writes what the caller saw. Returns whether it changed. */
		bool Observe(const T& a_value)
		{
			if (latest && *latest == a_value)
				return false;
			latest.emplace(a_value);
			Vars::Store().Set(variable, latest);
			Vars::Detail::NoteWrite(variable.index, "new value", "observed");
			return true;
		}

		/** @brief For DependsOn. */
		Vars::Var<std::optional<T>> Var() const { return variable; }

		/** @brief The value a revision carries. Null before the first Observe. */
		const T* Get(const Inputs& a_in) const
		{
			const auto* carried = a_in.Find(variable);
			return Pointer(carried ? *carried : latest);
		}

		/** @brief The value of the revision adopted last. Null before one carried it. */
		const T* Adopted() const
		{
			const auto* values = Vars::Detail::AdoptedValues();
			return values && variable.index < values->Size() ? Pointer(values->Get(variable)) : nullptr;
		}

		/** @brief The newest value written, or null. Valid until the next Observe. Not for keys. */
		const T* Latest() const { return Pointer(latest); }

	private:
		static const T* Pointer(const std::optional<T>& a_value) { return a_value ? &*a_value : nullptr; }

		Vars::Var<std::optional<T>> variable;
		std::optional<T> latest;
	};
}
