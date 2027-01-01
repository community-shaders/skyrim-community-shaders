#pragma once

#include "SceneRenderer/Api/TableFamilies.h"
#include "SceneRenderer/Runtime/KeptState.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer::Extensions
{
	// Grow this before registering more. A SceneFit bounds each family's rows.
	inline constexpr std::uint32_t kTableFamilySlots = 4;
	inline constexpr std::uint32_t kNoFamilyRow = ~0u;
	// The replay log's length. A copy further behind is copied whole.
	inline constexpr std::size_t kMarkedRowsKept = 1u << 14;

	struct TableFamilyColumns
	{
		std::uint64_t stamp = 0;  // moved by every write, so publication copies the family only when it moved
								  // Moved by NoteWrite but not by Mark. A copy at this value differs only in rows marked since, which publication replays.
		std::uint64_t written = 0;
		// For any write other than a marked row's own columns. The next publication copies the family whole.
		void NoteWrite()
		{
			++stamp;
			++written;
		}
		std::shared_ptr<void> columns;  // this tables' own, never shared with another tables
		// Per object slot, the row it references. kNoFamilyRow means none, and values from rowsEnd up carry the feature's own meaning.
		std::vector<std::uint32_t> objectRow;
		std::vector<std::uint32_t> rowTag;  // per row, its listing generation, carried in the record beside the row
		// Copied from the registration so per-object readers never touch the registry.
		std::uint32_t rowsEnd = ~0u, recordWord = ~0u;
		std::uint32_t recordShift = 0, recordBias = 0;
		bool recordTag = true, journaled = false;
		// Rows written since what the commit hook's buffer holds. Copied with every publication. Unused unless journaled.
		ChangeJournal journal;
		// Every marked row in order, with chunks shared with the publications' copies.
		SharedEventLog<std::uint32_t> markedRows;

		// For a write of a_row's own columns only.
		void Mark(std::uint32_t a_row)
		{
			journal.Mark(a_row);
			markedRows.Push(a_row);
			markedRows.Trim(kMarkedRowsKept);
			++stamp;
		}
		const ChangeJournal& Journal() const { return journal; }
		// What a commit hook holds once it has sent every run.
		std::uint64_t ContentEpoch() const { return journal.ContentEpoch(); }

		std::uint32_t RowOf(std::uint32_t a_object) const { return a_object < objectRow.size() ? objectRow[a_object] : kNoFamilyRow; }
		// (row + bias) << shift, or 0 if it does not fit above the shift.
		std::uint32_t RecordReferenceOf(std::uint32_t a_row) const
		{
			const std::uint64_t biased = std::uint64_t(a_row) + recordBias;
			return biased < (std::uint64_t(1) << (32 - recordShift)) ? static_cast<std::uint32_t>(biased << recordShift) : 0u;
		}
		// The row reference and the row's tag, which is 0 without recordTag.
		std::array<std::uint32_t, 2> RecordWordsOf(std::uint32_t a_object) const
		{
			const std::uint32_t row = RowOf(a_object);
			if (row == kNoFamilyRow)
				return { 0u, 0u };
			return { RecordReferenceOf(row), !recordTag ? 0u : row >= rowsEnd  ? row :
														   row < rowTag.size() ? rowTag[row] :
																				 0u };
		}
		// Core's bits below the shift are kept.
		void WriteRecordWords(std::uint32_t* a_record, std::uint32_t a_object) const
		{
			if (recordWord == ~0u)
				return;
			const auto words = RecordWordsOf(a_object);
			a_record[recordWord] |= words[0];
			if (recordTag)
				a_record[recordWord + 1] |= words[1];
		}
		// If not, the object waits for the buffers to grow.
		bool RowFits(std::uint32_t a_object, std::uint32_t a_rows) const
		{
			const std::uint32_t row = RowOf(a_object);
			return row >= rowsEnd || row < a_rows;
		}
	};

	// The families a SceneTables holds, by registration. Empty until the coordinator first writes one, and a missing family reads as empty.
	// Copying runs each family's assign. Moves and swaps go by pointer.
	class TableFamilies
	{
	public:
		TableFamilies() = default;
		TableFamilies(const TableFamilies& a_other);
		TableFamilies& operator=(const TableFamilies& a_other);
		TableFamilies(TableFamilies&&) noexcept = default;
		TableFamilies& operator=(TableFamilies&&) noexcept = default;

		std::span<const TableFamilyColumns> All() const { return entries; }
		const TableFamilyColumns* Find(Api::TableFamilyId a_id) const { return a_id.index < entries.size() ? &entries[a_id.index] : nullptr; }
		template <class T>
		const T* Columns(Api::TableFamilyId a_id) const
		{
			const auto* family = Find(a_id);
			return family ? static_cast<const T*>(family->columns.get()) : nullptr;
		}
		// Scene lane, live tables only. Makes every family first if none exist.
		TableFamilyColumns& Mutable(Api::TableFamilyId a_id);
		template <class T>
		T& MutableColumns(Api::TableFamilyId a_id)
		{
			return *static_cast<T*>(Mutable(a_id).columns.get());
		}

		void Clear();
		// Puts a retired row back on its family's free list.
		void Recycle(std::uint32_t a_family, std::uint32_t a_row);
		// Any write changes it.
		std::uint64_t StampSum() const;
		// One value covering what a revision's requirements read, to decide if a revision can be reused. Each family contributes its row
		// count if it reports one, and otherwise its stamp.
		std::uint64_t RequirementsWitness() const;
		// The publication's copy. Each family is kept if unchanged, replayed if only marks moved it, and otherwise copied.
		void Publish(const TableFamilies& a_from, bool a_replayable);
		std::uint64_t StampOf(std::uint32_t a_family) const { return a_family < entries.size() ? entries[a_family].stamp : 0; }
		// Scene lane, live tables. Trims each journaled family's journal to the content epoch its commit hook last reported sent. Forces no
		// publication, because a trim changes no row and ForEachRun skips runs the holder already has.
		void TakeSent();
		// Scene lane, live tables, after a publication copied them. Closes each journaled family's content epoch: a commit hook that sent
		// the publication's rows at that epoch would skip a row marked later in it.
		void ClosePublished();

	private:
		void MakeAll();
		void Assign(std::size_t a_family, const TableFamilyColumns& a_from);
		// Replays the rows marked since a_family's copy. Returns false if it cannot.
		bool ReplayMarked(std::size_t a_family, const TableFamilyColumns& a_from);

		std::vector<TableFamilyColumns> entries;
	};

	// Render thread. A journaled family's commit hook reports that its buffer holds a_id's rows at a_contentEpoch. Latest wins, with no
	// wake: the next pass picks it up.
	void TableFamilySent(Api::TableFamilyId a_id, std::uint64_t a_contentEpoch);
	// Render thread, per revision. The rows that resources sized by a_family must hold, or 0.
	std::uint32_t TableFamilyRows(const TableFamilies& a_tables, Api::TableFamilyId a_family);
}
