// What an upload sends of a kept array: the runs and the values laid over them reach every byte once, and rows between near runs go along.
#include "Check.h"
#include "SceneRenderer/Gpu/ScatterRuns.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <vector>

namespace
{
	using namespace SceneRenderer;

	struct Range
	{
		const void* data = nullptr;
		std::size_t size = 0;
		std::size_t dstOffset = 0;
	};
	using Bytes = std::vector<std::byte>;
	constexpr std::size_t kArray = 8192, kGap = 64, kPiece = 48, kEntry = 32;
	static_assert(kGap >= 2 * kEntry);

	/** @brief A run's staging: an entry for each piece, and its rows padded to 16 bytes. */
	std::uint64_t ScatterBytes(std::size_t a_bytes) { return (a_bytes + kPiece - 1) / kPiece * kEntry + (a_bytes + 15) / 16 * 16; }

	/** @brief Sorted ranges of whole rows that do not touch, over a_rows. */
	std::vector<Range> SomeRanges(std::mt19937& a_random, const Bytes& a_rows, std::size_t a_step)
	{
		std::vector<Range> ranges;
		for (std::size_t at = a_random() % a_step * 16; at < kArray;) {
			const std::size_t size = std::min<std::size_t>((1 + a_random() % 20) * 16, kArray - at);
			ranges.push_back({ a_rows.data() + at, size, at });
			at += size + (1 + a_random() % a_step) * 16;
		}
		return ranges;
	}

	/** @brief Sends as the upload does, in pieces of a_piece bytes, and counts how often each byte is written. */
	Bytes Sent(const std::vector<Range>& a_runs, std::span<const Range> a_patches, std::size_t a_piece, Bytes a_version, std::vector<int>& a_writes)
	{
		a_writes.assign(kArray, 0);
		std::size_t next = 0;
		for (const auto& run : a_runs)
			for (std::size_t copied = 0; copied < run.size; copied += a_piece) {
				const std::size_t bytes = std::min(a_piece, run.size - copied), first = run.dstOffset + copied;
				Bytes staged(static_cast<const std::byte*>(run.data) + copied, static_cast<const std::byte*>(run.data) + copied + bytes);
				ScatterRuns::Patch(staged.data(), first, bytes, a_patches, next);
				for (std::size_t i = 0; i < bytes; ++i) {
					a_version[first + i] = staged[i];
					++a_writes[first + i];
				}
			}
		return a_version;
	}

	void Uploads()
	{
		std::mt19937 random(7);
		for (int round = 0; round < 400; ++round) {
			Bytes rows(kArray), patched(kArray), version(kArray);
			for (std::size_t i = 0; i < kArray; ++i) {
				rows[i] = static_cast<std::byte>(random());
				patched[i] = static_cast<std::byte>(random());
			}
			const auto changed = round % 5 ? SomeRanges(random, rows, 1 + round % 90) : std::vector<Range>{};
			const auto patches = SomeRanges(random, patched, 1 + round % 70);
			// The version holds all but the changed rows, and old values where the patches go.
			version = rows;
			for (const auto& range : changed)
				std::fill_n(version.begin() + static_cast<std::ptrdiff_t>(range.dstOffset), range.size, std::byte{ 0 });

			auto runs = changed;
			ScatterRuns::Join(runs, std::span<const Range>(patches), rows.data(), kGap);
			for (std::size_t i = 1; i < runs.size(); ++i)
				Require(runs[i].dstOffset > runs[i - 1].dstOffset + runs[i - 1].size + kGap, "runs lie more than the gap apart");
			for (const auto& run : runs)
				Require(run.data == rows.data() + run.dstOffset, "a run is the array's own rows");

			auto expected = rows;
			for (const auto& patch : patches)
				std::copy_n(patched.begin() + static_cast<std::ptrdiff_t>(patch.dstOffset), patch.size, expected.begin() + static_cast<std::ptrdiff_t>(patch.dstOffset));
			std::uint64_t staged = 0;
			for (const auto& run : runs)
				staged += ScatterBytes(run.size);
			Require(staged <= ScatterRuns::MostBytes(kArray, kPiece, kEntry), "no upload passes the most a version takes");
			std::vector<int> writes;
			const auto sent = Sent(runs, patches, kPiece, version, writes);
			Require(sent == expected, "the version holds the rows with the patches over them");
			for (const int count : writes)
				Require(count <= 1, "no byte is sent twice");
		}
	}

	/** @brief The two ends: the whole version in one run, and the most runs there can be. */
	void Bound()
	{
		for (const std::size_t version : { 8, 40, 48, 4096, 16384, 100'000 }) {
			const auto most = ScatterRuns::MostBytes(version, kPiece, kEntry);
			Require(ScatterBytes(version) <= most, "a whole version fits");
			for (const std::size_t row : { 8, 16, 24, 160 }) {
				std::uint64_t staged = 0;
				for (std::size_t at = 0; at + row <= version; at += row + kGap + 8)
					staged += ScatterBytes(row);
				Require(staged <= most, "single rows as close as runs can be fit");
			}
		}
	}
}

int main()
{
	Uploads();
	Bound();
}
