#include "Serialization.h"
#include "Session.h"

namespace SkinPaint
{
	namespace
	{
		constexpr uint32_t recordType = 0x504D4B31;
		struct Record
		{
			char name[96];
			Material value;
		};
		static_assert(sizeof(Record) == 104);

		void Save(SKSE::SerializationInterface* stream)
		{
			std::scoped_lock lock(guard);
			for (const auto& [layer, value] : edit.saved) {
				Record record{};
				record.value = value;
				if (strcpy_s(record.name, layer.name().c_str()) || !stream->WriteRecord(recordType, 1, record))
					logger::warn("[Advanced Skin] Could not write paint record");
			}
		}
		void Load(SKSE::SerializationInterface* stream, uint32_t version, uint32_t size)
		{
			Record record{};
			if (version != 1 || size != sizeof(record) || stream->ReadRecordData(record) != sizeof(record) ||
				record.name[95] || unsigned(record.value.roughness) > 100 || unsigned(record.value.metallic) > 100)
				return;
			if (auto layer = LayerID::parse(record.name); layer && layer->editable()) {
				std::scoped_lock lock(guard);
				edit.saved[*layer] = record.value;
				dirty = true;
			}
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
