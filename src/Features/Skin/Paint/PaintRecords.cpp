#include "Serialization.h"
#include "Session.h"

namespace SkinPaint
{
	namespace
	{
		constexpr uint32_t recordType = 0x53504E54;  // SPNT
		constexpr uint32_t recordVersion = 1;
		// Store the numeric layer identity and exact slider hundredths.
		// Preset strings and JSON belong to the RaceMenu interchange format.
		struct Record
		{
			uint16_t slot;
			Part part;
			uint8_t spell;
			uint8_t roughness;
			uint8_t metallic;
		};
		static_assert(sizeof(Record) == 6);

		void Save(Serialization::Interface* stream)
		{
			std::scoped_lock lock(guard);
			for (const auto& [layer, value] : edit.saved) {
				const Record record{ static_cast<uint16_t>(layer.slot), layer.part, static_cast<uint8_t>(layer.spell),
					static_cast<uint8_t>(value.roughness), static_cast<uint8_t>(value.metallic) };
				if (!stream->WriteRecord(recordType, recordVersion, record))
					logger::warn("[Advanced Skin] Could not write paint record");
			}
		}
		void Load(Serialization::Interface* stream, uint32_t version, uint32_t size)
		{
			Record record{};
			if (version != recordVersion || size != sizeof(record) || stream->ReadRecordData(record) != sizeof(record) ||
				record.spell > 1 || record.roughness > 100 || record.metallic > 100)
				return;
			const LayerID layer{ record.part, record.slot, record.spell != 0 };
			if (!layer.editable())
				return;
			std::scoped_lock lock(guard);
			edit.saved[layer] = { record.roughness, record.metallic };
			dirty = true;
		}
		void Revert()
		{
			std::scoped_lock lock(guard);
			edit = {};
			dirty = true;
		}
	}

	bool RegisterRecords()
	{
		return Serialization::Register({ recordType, Save, Load, Revert });
	}
}
