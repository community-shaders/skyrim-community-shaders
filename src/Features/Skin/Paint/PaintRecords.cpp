#include "Serialization.h"
#include "Session.h"

namespace SkinPaint
{
	namespace
	{
		constexpr uint32_t recordType = 0x53504E54;  // SPNT
		constexpr uint32_t slotVersion = 1;
		constexpr uint32_t tintVersion = 2;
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
		struct TintRecord
		{
			uint64_t texture;
			uint16_t occurrence;
			uint16_t groupSize;
			uint8_t type;
			uint8_t roughness;
			uint8_t metallic;
			uint8_t reserved;
		};
		static_assert(sizeof(TintRecord) == 16);

		Materials SaveSnapshot()
		{
			std::scoped_lock lock(guard);
			// A save may overtake the queued confirmation. Validate a copy so
			// the normal task still owns the live commit and any notification.
			if (edit.awaitingTint() && collectorThread == std::this_thread::get_id()) {
				auto snapshot = edit;
				snapshot.confirmTint(ReadTintSlots());
				return std::move(snapshot.saved);
			}
			// Without a game-thread checkpoint the same cached binding can
			// describe a surviving tint or a replaced one. Keep the live task.
			if (edit.awaitingTint())
				logger::warn("[Advanced Skin] Saving confirmed paint only. Tint validation is still pending.");
			return edit.saved;
		}

		void Save(Serialization::Interface* stream)
		{
			for (const auto& [layer, value] : SaveSnapshot()) {
				const Record record{ static_cast<uint16_t>(layer.slot), layer.part, static_cast<uint8_t>(layer.spell),
					static_cast<uint8_t>(value.roughness), static_cast<uint8_t>(value.metallic) };
				const bool ok = layer.bound() ?
				                    stream->WriteRecord(recordType, tintVersion, TintRecord{ layer.texture, record.slot, layer.groupSize, layer.tintType, record.roughness, record.metallic, 0 }) :
				                    stream->WriteRecord(recordType, slotVersion, record);
				if (!ok)
					logger::warn("[Advanced Skin] Could not write paint record");
			}
		}
		void Load(Serialization::Interface* stream, uint32_t version, uint32_t size)
		{
			LayerID layer{};
			Material value;
			if (version == slotVersion) {
				Record record{};
				if (size != sizeof(record) || stream->ReadRecordData(record) != sizeof(record) || record.spell > 1)
					return;
				layer = { record.part, record.slot, record.spell != 0 };
				value = { record.roughness, record.metallic };
			} else if (version == tintVersion) {
				TintRecord record{};
				if (size != sizeof(record) || stream->ReadRecordData(record) != sizeof(record) || record.reserved || record.type > 14)
					return;
				layer = { Part::Tint, record.occurrence, false, record.type, record.groupSize, record.texture };
				value = { record.roughness, record.metallic };
			} else {
				return;
			}
			if (!layer.editable() || value.roughness > 100 || value.metallic > 100)
				return;
			std::scoped_lock lock(guard);
			edit.saved[layer] = value;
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
		return Serialization::Register({ recordType, Save, Load, Revert, ConfirmTint });
	}
}
