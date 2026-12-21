#pragma once

#include "Layers.h"
#include <cmath>
#include <memory>
#include <nlohmann/json.hpp>

namespace SkinPaint::Presets
{
	struct RecoveryRequired : std::runtime_error
	{
		using std::runtime_error::runtime_error;
	};
	using Json = nlohmann::json;
	constexpr auto key = "pbrMakeup";
	// A transaction spans exactly one synchronous CharGen operation.
	class Transaction
	{
	public:
		explicit Transaction(const std::string& path, const Materials* saving = nullptr);
		~Transaction();
		const std::string& nativePath() const;
		Materials finish();

	private:
		struct State;
		std::unique_ptr<State> state;
	};
	inline void Check(bool ok, const char* message)
	{
		if (!ok)
			throw std::runtime_error(message);
	}
	inline std::string Encode(const Materials& layers)
	{
		std::string out = R"({"version":1,"layers":{)";
		bool first = true;
		for (auto& [layer, v] : layers) {
			Check(layer.editable() && unsigned(v.roughness) <= 100 && unsigned(v.metallic) <= 100, "Invalid layer");
			if (!first)
				out += ',';
			first = false;
			out += std::format(R"("{}":{{"roughness":{:.2f},"metallic":{:.2f}}})", layer.name(), v.roughness / 100., v.metallic / 100.);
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
	inline Materials Decode(const Json& root)
	{
		Materials values;
		if (!root.contains(key))
			return values;
		const auto& pm = root.at(key);
		Check(pm.at("version") == 1, "Unsupported preset extension");
		const auto& layers = pm.at("layers");
		Check(layers.is_object() && layers.size() <= 36864, "Invalid layer map");
		for (auto& [id, v] : layers.items()) {
			auto layer = LayerID::parse(id);
			Check(layer && layer->editable(), "Unknown layer name");
			Check(values.emplace(*layer, Material{ Amount(v.at("roughness")), Amount(v.at("metallic")) }).second,
				"Duplicate material layer");
		}
		return values;
	}
}
