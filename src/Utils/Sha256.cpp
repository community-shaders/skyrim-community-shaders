#include "Utils/Sha256.h"

#include <bcrypt.h>

#include <array>
#include <cassert>
#include <climits>
#include <format>
#include <fstream>
#include <iterator>
#include <vector>

namespace
{
	constexpr size_t kDigestSize = 32;
	constexpr size_t kHexCharsPerByte = 2;
	constexpr size_t kReadChunkSize = 64 * 1024;

	/** @brief One BCrypt SHA-256 computation; any failure makes FinishHex() return nullopt. */
	class Hasher
	{
	public:
		Hasher()
		{
			if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
				ok = BCRYPT_SUCCESS(BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0));
		}

		~Hasher()
		{
			if (hash)
				BCryptDestroyHash(hash);
			if (algorithm)
				BCryptCloseAlgorithmProvider(algorithm, 0);
		}

		Hasher(const Hasher&) = delete;
		Hasher& operator=(const Hasher&) = delete;

		void Update(std::span<const std::byte> a_data)
		{
			if (a_data.empty())
				return;
			assert(a_data.size() <= ULONG_MAX);
			// BCryptHashData takes a non-const pointer but does not write through it
			ok = ok && BCRYPT_SUCCESS(BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<std::byte*>(a_data.data())), static_cast<ULONG>(a_data.size()), 0));
		}

		std::optional<std::string> FinishHex()
		{
			std::array<UCHAR, kDigestSize> digest{};
			if (!ok || !BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0)))
				return std::nullopt;
			std::string hex;
			hex.reserve(kDigestSize * kHexCharsPerByte);
			for (const auto byte : digest)
				std::format_to(std::back_inserter(hex), "{:02x}", byte);
			return hex;
		}

	private:
		BCRYPT_ALG_HANDLE algorithm = nullptr;
		BCRYPT_HASH_HANDLE hash = nullptr;
		bool ok = false;
	};
}

namespace Util
{
	std::optional<std::string> Sha256(std::span<const std::byte> a_data)
	{
		Hasher hasher;
		hasher.Update(a_data);
		return hasher.FinishHex();
	}

	std::optional<std::string> Sha256File(const std::filesystem::path& a_path)
	{
		std::ifstream file(a_path, std::ios::binary);
		if (!file)
			return std::nullopt;
		Hasher hasher;
		std::vector<std::byte> buffer(kReadChunkSize);
		do {
			file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
			hasher.Update({ buffer.data(), static_cast<size_t>(file.gcount()) });
		} while (file);
		if (file.bad())
			return std::nullopt;
		return hasher.FinishHex();
	}
}
