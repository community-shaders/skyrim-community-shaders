#pragma once

// Sections that are a function and a name.

#include "Section.h"

#include <optional>
#include <span>

namespace Diagnostics::Capture
{
	/** @brief One file of a section's folder, or of the capture's when the name has none. */
	struct File
	{
		std::string name;
		std::string text;
		std::string state = "ok";  // its manifest note, once it is written
		bool binary = false;       // written as it is, without the redaction
	};
	using Files = std::vector<File>;

	/** @brief Writes a_files, each noted with its own state once it is written. Packaging worker. */
	void WriteFiles(Writer& a_writer, Files a_files);

	/** @brief When a snapshot is taken. */
	enum class Moment : std::uint8_t
	{
		End,          // <name>
		StartAndEnd,  // start/<name> and end/<name>
	};

	/**
	 * @brief A text as it is at the window's end, or at its start and its end. a_read runs on a_thread and gets "start" or "end". A throw
	 * is the file's failure.
	 */
	void RegisterSnapshot(std::string a_file, Thread a_thread, Moment a_moment, std::function<std::string(std::string_view a_label)> a_read, int a_order = 0);

	/** @brief What a recorder's section calls. Render thread. Those left empty do nothing. */
	struct Recorder
	{
		std::function<std::string()> unavailable;
		std::function<void(Context&)> begin;
		std::function<Files(Context&)> end;  // the recording's files, written by the worker
		std::function<void()> cancel;
		std::function<bool()> armed;
	};

	/** @brief Something that is recorded over the window, by code that has a start and an end of its own. */
	void RegisterRecorder(Section a_section, Recorder a_recorder);

	/**
	 * @brief Something that is always recorded, in a ring: a_read cuts it to the capture's range and says what came before. It runs first
	 * on the packaging worker, when the window's last rows have come.
	 */
	void RegisterRing(Section a_section, std::function<Files(const Keys& a_start, const Keys& a_end)> a_read);

	/** @brief One value of a row of frames.csv. */
	struct Cell
	{
		double value = 0.0;
		std::int8_t decimals = -1;  // -1: empty
	};

	/** @brief The values one FrameColumns adds to a row, in its names' order. */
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

	/** @brief Columns of frames.csv, whose rows are the window's Presents. */
	struct FrameColumns
	{
		int place = 0;  // the lower further left
		std::vector<std::string> names;
		std::function<void(Row&)> sample;  // render thread, every Present of the window: one value for each name, in order
	};

	/** @brief Install only. */
	void RegisterFrameColumns(FrameColumns a_columns);

	/** @brief frames.csv's rows. The render thread fills them over the window, then the packaging worker reads them. */
	class FrameTable
	{
	public:
		/** @brief Forgets the rows and takes the memory for a_rows of them. */
		void Begin(std::size_t a_rows);
		/** @brief Adds a row, or counts it as dropped when there is no room. A source that throws leaves its columns empty. */
		void Sample();
		std::size_t Rows() const { return width ? cells.size() / width : 0; }
		std::uint64_t Dropped() const { return dropped; }
		/** @brief A column's place, for Value. */
		static std::optional<std::size_t> Column(std::string_view a_name);
		double Value(std::size_t a_row, std::size_t a_column) const { return cells[a_row * width + a_column].value; }
		/** @brief The table as CSV. a_more adds columns after the registered ones: their names, and a row's values with a comma before each. */
		std::string Csv(std::string_view a_moreNames, const std::function<void(std::string& a_out, std::size_t a_row)>& a_more) const;

	private:
		std::size_t width = 0, capacity = 0;
		std::vector<Cell> cells;
		std::uint64_t dropped = 0;
	};
}
