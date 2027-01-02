#pragma once

// Text tables that code anywhere fills while a capture's window records. Declare a Rows at namespace scope, and format a row only when
// Rows::Active. Outside a window a call site costs one load.

#include "Section.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace Diagnostics::Capture
{
	class Rows
	{
	public:
		/** @brief a_file is "<folder>/<name>". a_header is the first line, and a_about the file's text in the folder's README.txt. */
		Rows(std::string a_file, std::string a_header, std::string a_about);
		Rows(const Rows&) = delete;
		Rows& operator=(const Rows&) = delete;

		/** @brief True while a capture's window records. Window and Ms are this window's after it. Any thread. */
		static bool Active() { return recording.load(std::memory_order_acquire); }
		/** @brief The capture id of the newest window, zero before the first. For what a table keeps between two rows. Any thread. */
		static std::uint32_t Window() { return window.load(std::memory_order_relaxed); }

		/** @brief A steady-clock time as milliseconds since the window began, so that tables can be read side by side. Any thread. */
		static double Ms(std::int64_t a_ns) { return static_cast<double>(a_ns - began.load(std::memory_order_relaxed)) * 1e-6; }

		/** @brief Adds a line, without its line break. Nothing outside a window, and past kMaxRows it is only counted. Any thread. */
		void Add(std::string a_row);

	private:
		friend class RowsSection;

		static constexpr std::size_t kMaxRows = std::size_t(1) << 18;
		inline static std::atomic<bool> recording{ false };
		inline static std::atomic<std::uint32_t> window{ 0 };
		inline static std::atomic<std::int64_t> began{ 0 };

		const std::string file, header, about;
		std::mutex mutex;  // taken only while a window records, for the length of a push
		std::vector<std::string> rows;
		std::size_t dropped = 0;
	};

	/** @brief The section that writes every table. At install. */
	void RegisterRows();
}
