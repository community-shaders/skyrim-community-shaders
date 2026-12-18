#pragma once

// The main draw passes' pipeline statistics (PassStats in Resources.h) as the diagnostic capture reads them. Self-contained:
// the capture includes it without the render headers.

#include <array>
#include <atomic>
#include <cstdint>

namespace SceneRenderer::PassStatsCapture
{
	/** @brief True while a diagnostic capture records: the main passes record pipeline statistics, as under CS_DCLF_PASS_STATS. */
	inline std::atomic<bool> active{ false };

	/** @brief The pass kinds, in PassStats::Kind's order. */
	inline constexpr std::array<const char*, 4> kKindNames = { "depth", "depth phase two", "colour", "decals" };

	/** @brief The fields, in PassStats' order. */
	inline constexpr std::array<const char*, 4> kFieldNames = { "ia_vertices", "ia_primitives", "vs_invocations", "ps_invocations" };

	/** @brief Every run's last results of each pass kind, summed. */
	struct Sample
	{
		bool available = false;  // the query pool exists
		std::array<std::array<std::uint64_t, 4>, 4> sums{};  // [kind][field]
		std::array<std::uint32_t, 4> runs{};                // the runs summed, per kind
		std::array<std::uint32_t, 4> notRun{};              // ranges the GPU has not run since the last sample (still the sentinel)
		// Since the session started: the recordings that resolve each kind's queries, the run ranges handed out, and the runs refused
		// one because all were taken. A kind with no recordings was never recorded while the statistics were on.
		std::array<std::uint32_t, 4> recorded{};
		std::uint32_t rangesUsed = 0, rangesRefused = 0;
	};

	/** @brief Reads every run's last resolved results now. Any thread. Not available without the query pool. */
	Sample Read();
}
