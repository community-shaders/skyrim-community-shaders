#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace Util
{
	/** @brief Lowercase hex SHA-256 of a byte range, or nullopt if BCrypt fails. */
	std::optional<std::string> Sha256(std::span<const std::byte> a_data);

	/** @brief Lowercase hex SHA-256 of a file's contents, or nullopt if it cannot be read. */
	std::optional<std::string> Sha256File(const std::filesystem::path& a_path);
}
