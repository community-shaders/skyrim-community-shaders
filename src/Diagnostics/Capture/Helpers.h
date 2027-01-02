#pragma once

// Sections that are a function and a name.

#include "Section.h"

#include <map>
#include <optional>
#include <span>

namespace Diagnostics::Capture
{
	/** @brief One file of a section's folder, or of the capture's when the name has none. */
	struct File
	{
		std::string name;
		std::string text;
		std::string state = "ok";  // its manifest note
	};
	using Files = std::vector<File>;

	/** @brief Bytes that are no UTF-8 (a plugin's editor ID, a mod's file name) are replaced: a strict dump throws on them. */
	inline std::string JsonText(const nlohmann::json& a_value) { return a_value.dump(1, ' ', false, nlohmann::json::error_handler_t::replace); }

	/** @brief Packaging worker. */
	void WriteFiles(Writer& a_writer, Files a_files);

	/** @brief When a snapshot is taken. */
	enum class Moment : std::uint8_t
	{
		End,          // <name>
		StartAndEnd,  // start/<name> and end/<name>
	};

	/**
	 * @brief A text taken at a_moment. a_read runs on a_thread and gets "start" or "end". A throw is the file's failure.
	 */
	void RegisterSnapshot(std::string a_file, Thread a_thread, Moment a_moment, std::function<std::string(std::string_view a_label)> a_read, int a_order = kOrderDefault);

	/**
	 * @brief Something always recorded, in a ring: a_read cuts it to the capture's range. It runs first on the packaging worker, when the
	 * window's last rows have come.
	 */
	void RegisterRing(Section a_section, std::function<Files(const Keys& a_start, const Keys& a_end)> a_read);

	struct Cell
	{
		double value = 0.0;
		std::int8_t decimals = -1;  // -1: empty
	};

	class Row
	{
	public:
		Row(std::vector<Cell>& a_cells, std::size_t a_end) :
			cells(a_cells), end(a_end) {}
		void Whole(std::uint64_t a_value) { Put({ static_cast<double>(a_value), 0 }); }
		void Flag(bool a_value) { Whole(a_value ? 1 : 0); }
		void Real(double a_value, std::int8_t a_decimals) { Put({ a_value, a_decimals }); }
		void Empty() { Put({}); }

	private:
		void Put(Cell a_cell)
		{
			if (cells.size() < end)
				cells.push_back(a_cell);
		}
		std::vector<Cell>& cells;
		const std::size_t end;
	};

	/** @brief Columns of frames.csv, which has a row per Present of the window. */
	struct FrameColumns
	{
		int place = 0;  // the lower further left
		std::vector<std::string> names;
		std::function<void(Row&)> sample;  // render thread: one value for each name, in order
	};

	/** @brief Install only. */
	void RegisterFrameColumns(FrameColumns a_columns);

	/** @brief Filled by the render thread over the window, then read by the packaging worker. */
	class FrameTable
	{
	public:
		void Begin(std::size_t a_rows);
		/** @brief Adds a row, or counts it as dropped when there is no room. */
		void Sample();
		std::size_t Rows() const { return width ? cells.size() / width : 0; }
		std::uint64_t Dropped() const { return dropped; }
		/** @brief Rows whose source threw, by the source's first column. Those cells are empty. */
		const std::map<std::string, std::uint64_t>& Failed() const { return failed; }
		std::string Csv() const;

	private:
		std::size_t width = 0, capacity = 0;
		std::vector<Cell> cells;
		std::uint64_t dropped = 0;
		std::map<std::string, std::uint64_t> failed;
	};
}
