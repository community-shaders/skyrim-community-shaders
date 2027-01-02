#include "Rows.h"

#include <chrono>
#include <map>
#include <memory>
#include <utility>

namespace Diagnostics::Capture
{
	namespace
	{
		/** @brief Filled while the statics are made, and read-only after that. */
		std::vector<Rows*>& AllRows()
		{
			static std::vector<Rows*> all;
			return all;
		}
	}

	Rows::Rows(std::string a_file, std::string a_header, std::string a_about) :
		file(std::move(a_file)), header(std::move(a_header)), about(std::move(a_about))
	{
		AllRows().push_back(this);
	}

	void Rows::Add(std::string a_row)
	{
		std::lock_guard lock(mutex);
		if (!Active())
			return;
		if (rows.size() < kMaxRows)
			rows.push_back(std::move(a_row));
		else
			++dropped;
	}

	class RowsSection final : public Contributor
	{
	public:
		void Begin(Context& a_context) override
		{
			Clear();
			Rows::began.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
			Rows::window.store(a_context.Id(), std::memory_order_relaxed);
			Rows::recording.store(true, std::memory_order_release);
		}
		void End(Context&) override
		{
			Rows::recording.store(false, std::memory_order_release);
			for (Rows* table : AllRows()) {
				std::lock_guard lock(table->mutex);
				taken.push_back({ table, std::exchange(table->rows, {}), std::exchange(table->dropped, 0) });
			}
		}
		void Cancel() override
		{
			Rows::recording.store(false, std::memory_order_release);
			Clear();
		}
		bool Armed() const override { return Rows::Active(); }
		void Write(Writer& a_writer) override
		{
			std::map<std::string, std::string> readmes;  // by folder
			for (auto& [table, rows, dropped] : std::exchange(taken, {})) {
				std::string text = table->header + '\n';
				for (const auto& row : rows)
					text += row + '\n';
				if (dropped)
					text += "# " + std::to_string(dropped) + " more rows left out\n";
				a_writer.Text(table->file, std::move(text));
				const auto slash = table->file.find('/');
				readmes[table->file.substr(0, slash)] += table->file.substr(slash + 1) + "\n" + table->about + "\n";
			}
			for (auto& [folder, text] : readmes)
				a_writer.Text(folder + "/README.txt", std::move(text));
		}

	private:
		void Clear()
		{
			taken.clear();
			for (Rows* table : AllRows()) {
				std::lock_guard lock(table->mutex);
				table->rows.clear();
				table->dropped = 0;
			}
		}

		struct Taken
		{
			const Rows* table;
			std::vector<std::string> rows;
			std::size_t dropped;
		};
		std::vector<Taken> taken;
	};

	void RegisterRows() { Register({ .name = "rows" }, std::make_unique<RowsSection>()); }
}
