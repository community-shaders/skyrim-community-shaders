#pragma once

#include <array>
#include <charconv>
#include <compare>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string_view>

namespace SkinPaint
{
	enum class Part : uint8_t
	{
		// Stable values in the skin paint co-save record.
		Body = 0,
		Hands = 1,
		Feet = 2,
		Face = 3,
		Hair = 4,
		Tint = 5
	};
	constexpr std::array<std::string_view, 5> parts{ "Body", "Hands", "Feet", "Face", "Hair" };
	struct LayerID
	{
		Part part;
		unsigned slot;
		bool spell = false;
		auto operator<=>(const LayerID&) const = default;

		// Geometry classification also covers hair and slots outside the picker range.
		bool editable() const { return slot <= 4095 && (part <= Part::Face || (part == Part::Tint && !spell)); }

		std::string name() const
		{
			if (part == Part::Tint)
				return std::format("Tint [{}]", slot);
			return std::format("{} [{}Ovl{}]", parts.at(static_cast<size_t>(part)), spell ? "S" : "", slot);
		}

		/// Parse BSFixedString names once, irrespective of which mod interned the name first.
		static std::optional<LayerID> parse(std::string_view name)
		{
			if (!name.ends_with(']'))
				return {};
			const auto at = name.find(" [");
			if (at != 4 && at != 5)
				return {};
			auto digits = name.substr(at + 2, name.size() - at - 3);
			Part part = Part::Tint;
			bool spell = false;
			if (!name.starts_with("Tint [")) {
				size_t index = 0;
				for (; index < parts.size(); ++index)
					if (at == parts[index].size() && !_strnicmp(name.data(), parts[index].data(), at))
						break;
				if (index == parts.size())
					return {};
				part = static_cast<Part>(index);
				spell = digits.size() >= 4 && !_strnicmp(digits.data(), "SOvl", 4);
				if (!spell && (digits.size() < 3 || _strnicmp(digits.data(), "Ovl", 3)))
					return {};
				digits.remove_prefix(spell ? 4 : 3);
			}
			unsigned slot{};
			auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), slot);
			if (error != std::errc{} || end != digits.data() + digits.size())
				return {};
			return LayerID{ part, slot, spell };
		}
	};
}
