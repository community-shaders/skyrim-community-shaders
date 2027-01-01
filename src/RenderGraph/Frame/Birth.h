#pragma once

#include <array>
#include <cstdint>

/**
* @brief What a declared texture's version holds before its first writer runs. The revision lane applies it to every version, exported
* ones too, and a version is ready only once its birth is done. Nothing in the frame clears or fills a version for its first contents.
*/
namespace RenderGraph::Frame
{
	class Birth
	{
	public:
		enum class Kind : std::uint8_t
		{
			Unset,      // not given: History is born Zero, everything else Undefined
			Undefined,  // the first writer writes the whole texture; the only birth a depth or multisampled texture may have
			Zero,
			Value,  // every texel one value, given as floats and encoded in the texture's format
		};

		static Birth Undefined() { return Birth(Kind::Undefined); }
		static Birth Zero() { return Birth(Kind::Zero); }
		static Birth Value(std::array<float, 4> a_value)
		{
			Birth birth(Kind::Value);
			birth.value = a_value;
			return birth;
		}

		Birth() = default;

		Kind GetKind() const { return kind; }
		const std::array<float, 4>& GetValue() const { return value; }

		/** @brief Unset becomes Zero for a History texture the lane can write (a_writable: single-sampled colour), else Undefined. */
		Birth Resolved(bool a_history, bool a_writable) const
		{
			if (kind != Kind::Unset)
				return *this;
			return a_history && a_writable ? Zero() : Undefined();
		}

		/** @brief Whether the lane writes the version. */
		bool Writes() const { return kind == Kind::Zero || kind == Kind::Value; }

	private:
		explicit Birth(Kind a_kind) :
			kind(a_kind) {}

		Kind kind = Kind::Unset;
		std::array<float, 4> value{};
	};
}
