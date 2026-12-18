#pragma once
#include <charconv>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>

namespace SkinPaint
{
	struct Pair
	{
		int r = 50, m = 0;
		bool operator==(const Pair&) const = default;
	};
	// BSFixedString may return a different spelling for each slot. Keep a
	// canonical key for menu and persistence, never rename the actual shape.
	inline std::string OverlayKey(std::string_view name)
	{
		if (name.size() < 11 || name.size() > 16 || name.back() != ']')
			return {};
		auto at = name.find(" [");
		if (at != 4 && at != 5)
			return {};
		auto tag = name.substr(at + 2, name.size() - at - 3);
		bool spell = tag.size() > 4 && _strnicmp(tag.data(), "SOvl", 4) == 0;
		if (!spell && (tag.size() < 4 || _strnicmp(tag.data(), "Ovl", 3) != 0))
			return {};
		auto digits = tag.substr(spell ? 4 : 3);
		unsigned index = 0;
		auto [end, err] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
		if (err != std::errc{} || end != digits.data() + digits.size() || index > 4095 ||
			(digits.size() > 1 && digits.front() == '0'))
			return {};
		for (std::string_view part : { "Body", "Hands", "Feet", "Face" })
			if (at == part.size() && _strnicmp(name.data(), part.data(), at) == 0)
				return std::format("{} [{}Ovl{}]", part, spell ? "S" : "", index);
		return {};
	}
	// Keep the same identifiers as standalone PBR Makeup co-saves. The menu supplies an index
	// relative to one type, while the player stores all tints in one array.
	struct EditSession
	{
		using Map = std::map<std::string, Pair>;
		Map saved;
		std::map<std::pair<int, int>, std::string> masks;
		std::string id;
		std::optional<Pair> preview;
		std::string resolve(int type, int slot) const
		{
			if (slot < 0 || slot > 4095)
				return {};
			if (type >= 256 && type <= 259) {
				constexpr const char* part[] = { "Body", "Hands", "Feet", "Face" };
				return std::format("{} [Ovl{}]", part[type - 256], slot);
			}
			if (type < 0 || type > 14)
				return {};
			auto it = masks.find({ type, slot });
			return it != masks.end() ? it->second : std::string{};
		}
		int begin(int type, int slot)
		{
			preview.reset();
			id = resolve(type, slot);
			if (id.empty())
				return -1;
			auto it = saved.find(id);
			Pair v = it == saved.end() ? Pair{} : it->second;
			return v.r * 101 + v.m;
		}
		void update(int r, int m)
		{
			if (!id.empty() && unsigned(r) <= 100 && unsigned(m) <= 100)
				preview = Pair{ r, m };
		}
		void finish(bool accept)
		{
			if (accept && preview && !id.empty())
				saved[id] = *preview;
			id.clear();
			preview.reset();
		}
		Map effective() const
		{
			Map m = saved;
			if (preview && !id.empty())
				m[id] = *preview;
			return m;
		}
	};

	namespace Presets
	{
		using Json = nlohmann::json;
		using Map = EditSession::Map;
		constexpr auto key = "pbrMakeup";

		inline bool LayerName(std::string_view name)
		{
			for (std::string_view prefix : { "Tint [", "Face [Ovl", "Body [Ovl", "Hands [Ovl", "Feet [Ovl",
					 "Face [SOvl", "Body [SOvl", "Hands [SOvl", "Feet [SOvl" }) {
				if (!name.starts_with(prefix) || !name.ends_with(']'))
					continue;
				auto digits = name.substr(prefix.size(), name.size() - prefix.size() - 1);
				unsigned i = 0;
				auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), i);
				return ec == std::errc{} && end == digits.data() + digits.size() && i <= 4095 &&
				       (digits.size() == 1 || digits.front() != '0');
			}
			return false;
		}
		inline void Check(bool ok, const char* message)
		{
			if (!ok)
				throw std::runtime_error(message);
		}
		inline std::string Encode(const Map& layers)
		{
			std::string out = R"({"version":1,"layers":{)";
			bool first = true;
			for (auto& [name, v] : layers) {
				Check(LayerName(name) && unsigned(v.r) <= 100 && unsigned(v.m) <= 100, "Invalid layer");
				if (!first)
					out += ',';
				first = false;
				out += std::format(R"("{}":{{"roughness":{:.2f},"metallic":{:.2f}}})", name, v.r / 100., v.m / 100.);
			}
			return out + "}}";
		}
		inline int Amount(const Json& x)
		{
			Check(x.is_number(), "Missing material value");
			auto n = x.get<double>();
			Check(std::isfinite(n) && n >= 0 && n <= 1, "Material value out of range");
			return int(std::round(n * 100));
		}
		inline Map Decode(const Json& root)
		{
			Map values;
			if (!root.contains(key))
				return values;
			const auto& pm = root.at(key);
			Check(pm.at("version") == 1, "Unsupported preset extension");
			const auto& layers = pm.at("layers");
			Check(layers.is_object() && layers.size() <= 36864, "Invalid layer map");
			for (auto& [id, v] : layers.items()) {
				auto canonical = OverlayKey(id);
				const auto& normalized = canonical.empty() ? id : canonical;
				Check(LayerName(normalized), "Unknown layer name");
				Check(values.emplace(normalized, Pair{ Amount(v.at("roughness")), Amount(v.at("metallic")) }).second,
					"Duplicate material layer");
			}
			return values;
		}

	}
}
