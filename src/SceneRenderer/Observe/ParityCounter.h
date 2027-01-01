#pragma once

#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "SceneRenderer/Observe/ReportSchedule.h"

#include <cstdint>
#include <string>
#include <utility>

namespace DCLF::Diagnostics
{
	/** @brief A parity check's counters. Checked, differed, and the first difference. */
	struct ParityCounter
	{
		std::uint64_t checks = 0, mismatches = 0;
		std::string first;
		Reports::Crossing window;

		/** @brief Counts one comparison. a_describe() names the first difference. Returns a_equal. */
		template <class F>
		bool Check(bool a_equal, F&& a_describe)
		{
			++checks;
			if (!a_equal && mismatches++ == 0)
				first = a_describe();
			return a_equal;
		}
		/** @brief At the end of a round of checks, on their thread. Logs the verdict once a report window and starts again. */
		void Report(const char* a_name, const char* a_defect = "DIFFER")
		{
			if (!checks || !window.Due(SceneRenderer::SceneClock::Step()))
				return;
			if (mismatches)
				logger::warn("[DCLF] {}: {} checked, {} wrong <- {}; first: {}", a_name, checks, mismatches, a_defect, first);
			else
				logger::info("[DCLF] {}: {} checked <- OK", a_name, checks);
			checks = mismatches = 0;
			first.clear();
		}
	};
}
