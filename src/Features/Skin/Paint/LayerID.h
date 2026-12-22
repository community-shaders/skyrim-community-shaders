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
		// A legacy tint uses the absolute index. A bound tint uses the
		// occurrence within its type and texture, independent of array order.
		static constexpr uint8_t unbound = 0xff;
		uint8_t tintType = unbound;
		uint16_t groupSize = 0;
		uint64_t texture = 0;
		bool bound() const { return part == Part::Tint && tintType != unbound; }
		auto operator<=>(const LayerID&) const = default;

		// Geometry classification also covers hair and slots outside the picker range.
		bool editable() const
		{
			if (slot > 4095)
				return false;
			if (bound())
				return !spell && tintType <= 14 && slot < groupSize && groupSize <= 4096;
			return groupSize == 0 && tintType == unbound && texture == 0 && (part <= Part::Face || (part == Part::Tint && !spell));
		}

		std::string name() const
		{
			if (bound())
				return std::format("Tint [{}:{:016x}:{}:{}]", tintType, texture, slot, groupSize);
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
			if (part == Part::Tint && digits.contains(':')) {
				unsigned type{}, occurrence{};
				uint64_t asset{};
				const auto end = digits.data() + digits.size();
				auto [a, e1] = std::from_chars(digits.data(), end, type);
				if (e1 != std::errc{} || type > 14 || end - a < 19 || *a != ':' || a[17] != ':')
					return {};
				auto [b, e2] = std::from_chars(a + 1, a + 17, asset, 16);
				if (e2 != std::errc{} || b != a + 17)
					return {};
				auto [c, e3] = std::from_chars(b + 1, end, occurrence);
				if (e3 != std::errc{} || c == end || *c != ':')
					return {};
				uint16_t count{};
				auto [countEnd, e4] = std::from_chars(c + 1, end, count);
				if (e4 != std::errc{} || countEnd != end || occurrence >= count || count > 4096)
					return {};
				return LayerID{ Part::Tint, occurrence, false, static_cast<uint8_t>(type), count, asset };
			}
			unsigned slot{};
			auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), slot);
			if (error != std::errc{} || end != digits.data() + digits.size())
				return {};
			return LayerID{ part, slot, spell };
		}
	};
}
