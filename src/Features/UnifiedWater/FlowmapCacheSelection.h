#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace WaterFlowmapCacheSelection
{
	inline constexpr std::uintmax_t MaxFileBytes = 1024;
	inline constexpr unsigned SchemaVersion = 1;

	/** Validates the cache identity and a leaf name before any texture lookup. */
	inline std::optional<std::string> Read(const nlohmann::json& document, std::uint64_t cacheIdentity)
	{
		if (!document.is_object())
			return std::nullopt;
		const auto schema = document.find("schema");
		const auto identity = document.find("identity");
		const auto filename = document.find("filename");
		if (schema == document.end() || !schema->is_number_unsigned() || *schema != SchemaVersion ||
			identity == document.end() || !identity->is_number_unsigned() || *identity != cacheIdentity ||
			filename == document.end() || !filename->is_string())
			return std::nullopt;
		const auto& name = filename->get_ref<const std::string&>();
		// Generated names need only ASCII letters, digits, dots and minus signs.
		if (name.empty() || name.size() > 128 || name == "." || name == ".." ||
			name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-") != std::string::npos)
			return std::nullopt;
		return name;
	}

	/** Records the load-order/version identity alongside the validated texture name. */
	inline nlohmann::json Create(std::uint64_t cacheIdentity, const std::string& filename)
	{
		return { { "schema", SchemaVersion }, { "identity", cacheIdentity }, { "filename", filename } };
	}
}
