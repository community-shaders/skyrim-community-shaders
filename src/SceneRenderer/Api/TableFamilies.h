#pragma once

// Table families: a feature's own columns in the scene tables. The objects that reference a row keep it alive.

#include <cstdint>
#include <memory>
#include <string_view>

#include "SceneRenderer/Api/RegistrationId.h"

namespace SceneRenderer::Api
{
	using TableFamilyId = RegistrationId<struct TableFamilyTag>;

	/**
	 * @brief A table family. The coordinator's live tables and every publication each hold one, copied only when it changed.
	 * A row retired as LiveTables::kRetiredFamilyRow comes to recycle once no publication names it. A family that retires none leaves it null.
	 * Callbacks run on the scene lane, never per object.
	 * assignRow copies one marked row, so a publication of a journaled family replays only the marked ones.
	 */
	struct TableFamily
	{
		std::string_view name;  // plural, as in "<name> kept"
		std::shared_ptr<void> (*make)() = nullptr;
		void (*assign)(void* a_to, const void* a_from) = nullptr;
		void (*assignRow)(void* a_to, const void* a_from, std::uint32_t a_row) = nullptr;
		void (*clear)(void* a_columns) = nullptr;
		void (*recycle)(void* a_columns, std::uint32_t a_row) = nullptr;
		// Reference values from here up name no row and carry the feature's own meaning, such as TreeWind's nodeless trees.
		std::uint32_t rowsEnd = ~0u;
		// The object record word that carries the row, with the tag in the next word, or ~0u. Checked by Features/Manifest.cpp.
		std::uint32_t recordWord = ~0u;
		// The word holds (row + recordBias) << recordShift. A row that does not fit the bits above the shift is written as 0.
		std::uint32_t recordShift = 0, recordBias = 0;
		// false: one word and no tag, for families whose rows carry their own generation.
		bool recordTag = true;
		// Core keeps a journal of changed rows, so a commit hook can send only what its buffer lacks. The scene lane trims it to what was sent.
		bool journaled = false;
		// Render thread, per revision. The rows that Core buffers sized by this family must hold.
		std::uint32_t (*rows)(const void* a_columns) = nullptr;
	};
}
