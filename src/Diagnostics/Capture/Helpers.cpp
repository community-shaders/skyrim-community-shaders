#include "Helpers.h"

#include <algorithm>
#include <format>
#include <utility>

namespace Diagnostics::Capture
{
	namespace
	{
		class SnapshotSection final : public Contributor
		{
		public:
			SnapshotSection(std::string a_file, Thread a_thread, Moment a_moment, std::function<std::string(std::string_view)> a_read) :
				file(std::move(a_file)), thread(a_thread), moment(a_moment), read(std::move(a_read)) {}

			void Begin(Context& a_context) override { Take(a_context, moment == Moment::StartAndEnd ? "start" : ""); }
			void End(Context& a_context) override
			{
				if (moment == Moment::StartAndEnd)
					Take(a_context, "end");
			}

		private:
			void Take(Context& a_context, std::string a_label)
			{
				auto path = a_label.empty() ? file : a_label + '/' + file;
				a_context.RunOn(thread, path, [read = read, path, label = a_label.empty() ? std::string("end") : a_label](Answer& a_answer) { a_answer.File(path, read(label)); });
			}

			const std::string file;
			const Thread thread;
			const Moment moment;
			const std::function<std::string(std::string_view)> read;
		};

		class RecorderSection final : public Contributor
		{
		public:
			explicit RecorderSection(Recorder a_recorder) :
				calls(std::move(a_recorder)) {}

			std::string Unavailable() const override { return calls.unavailable ? calls.unavailable() : std::string{}; }
			void Begin(Context& a_context) override
			{
				files = {};
				if (calls.begin)
					calls.begin(a_context);
			}
			void End(Context& a_context) override
			{
				if (calls.end)
					files = calls.end(a_context);
			}
			void Cancel() override
			{
				if (calls.cancel)
					calls.cancel();
				files = {};
			}
			bool Armed() const override { return calls.armed && calls.armed(); }
			void Write(Writer& a_writer) override { WriteFiles(a_writer, std::exchange(files, {})); }

		private:
			const Recorder calls;
			Files files;
		};

		class RingSection final : public Contributor
		{
		public:
			explicit RingSection(std::function<Files(const Keys&, const Keys&)> a_read) :
				read(std::move(a_read)) {}
			void Write(Writer& a_writer) override
			{
				WriteFiles(a_writer, read(a_writer.Start(), a_writer.End()));
			}

		private:
			const std::function<Files(const Keys&, const Keys&)> read;
		};

		/** @brief The registered columns, left to right. */
		std::vector<FrameColumns>& AllColumns()
		{
			static std::vector<FrameColumns> columns;
			return columns;
		}
	}

	void WriteFiles(Writer& a_writer, Files a_files)
	{
		for (auto& file : a_files)
			if (file.binary ? a_writer.Binary(file.name, file.text) : a_writer.Text(file.name, std::move(file.text)))
				a_writer.Note(file.name, file.state);
	}

	void RegisterSnapshot(std::string a_file, Thread a_thread, Moment a_moment, std::function<std::string(std::string_view a_label)> a_read, int a_order)
	{
		Section section{ .name = a_file, .stage = a_moment == Moment::End ? Stage::Finish : Stage::Window, .order = a_order };
		Register(std::move(section), std::make_unique<SnapshotSection>(std::move(a_file), a_thread, a_moment, std::move(a_read)));
	}

	void RegisterRecorder(Section a_section, Recorder a_recorder) { Register(std::move(a_section), std::make_unique<RecorderSection>(std::move(a_recorder))); }

	void RegisterRing(Section a_section, std::function<Files(const Keys&, const Keys&)> a_read)
	{
		// Ahead of every other section: the ring goes on while the worker writes.
		a_section.stage = Stage::AsPlayed;
		a_section.order = -1000;
		Register(std::move(a_section), std::make_unique<RingSection>(std::move(a_read)));
	}

	void RegisterFrameColumns(FrameColumns a_columns)
	{
		auto& all = AllColumns();
		const auto at = std::ranges::upper_bound(all, a_columns.place, {}, &FrameColumns::place);
		all.insert(at, std::move(a_columns));
	}

	void FrameTable::Begin(std::size_t a_rows)
	{
		width = 0;
		for (const auto& columns : AllColumns())
			width += columns.names.size();
		capacity = a_rows;
		dropped = 0;
		cells.clear();
		cells.reserve(width * capacity);
	}

	void FrameTable::Sample()
	{
		if (Rows() >= capacity) {
			++dropped;
			return;
		}
		for (const auto& columns : AllColumns()) {
			const auto end = cells.size() + columns.names.size();
			Row row(cells, end);
			try {
				columns.sample(row);
			} catch (...) {
			}
			cells.resize(end);
		}
	}

	std::optional<std::size_t> FrameTable::Column(std::string_view a_name)
	{
		std::size_t at = 0;
		for (const auto& columns : AllColumns())
			for (const auto& name : columns.names) {
				if (name == a_name)
					return at;
				++at;
			}
		return std::nullopt;
	}

	std::string FrameTable::Csv(std::string_view a_moreNames, const std::function<void(std::string& a_out, std::size_t a_row)>& a_more) const
	{
		std::string out;
		for (const auto& columns : AllColumns())
			for (const auto& name : columns.names) {
				if (!out.empty())
					out += ',';
				out += name;
			}
		out.append(a_moreNames).append("\n");
		for (std::size_t row = 0; row < Rows(); ++row) {
			for (std::size_t column = 0; column < width; ++column) {
				if (column)
					out += ',';
				if (const auto& cell = cells[row * width + column]; cell.decimals >= 0)
					std::format_to(std::back_inserter(out), "{:.{}f}", cell.value, static_cast<int>(cell.decimals));
			}
			if (a_more)
				a_more(out, row);
			out += '\n';
		}
		return out;
	}
}
