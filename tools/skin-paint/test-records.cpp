#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <vector>

// Standalone test translation unit. Substitute only the SKSE stream and logger.
namespace logger
{
	void warn(const char*) { assert(false); }
}
namespace SKSE
{
	struct SerializationInterface
	{
		struct Chunk
		{
			uint32_t type, version;
			std::vector<uint8_t> bytes;
		};
		std::vector<Chunk> records;
		uint32_t id = 0;
		size_t next = 0;
		using Callback = void (*)(SerializationInterface*);
		Callback save = nullptr, load = nullptr, revert = nullptr;
		void SetUniqueID(uint32_t value) { id = value; }
		void SetRevertCallback(Callback f) { revert = f; }
		void SetSaveCallback(Callback f) { save = f; }
		void SetLoadCallback(Callback f) { load = f; }
		bool GetNextRecordInfo(uint32_t& type, uint32_t& version, uint32_t& size)
		{
			if (next == records.size())
				return false;
			auto& entry = records[next++];
			type = entry.type;
			version = entry.version;
			size = uint32_t(entry.bytes.size());
			return true;
		}
		template <class T>
		bool WriteRecord(uint32_t type, uint32_t version, const T& record)
		{
			auto start = reinterpret_cast<const uint8_t*>(&record);
			records.push_back({ type, version, { start, start + sizeof(T) } });
			return true;
		}
		template <class T>
		uint32_t ReadRecordData(T& record)
		{
			auto& bytes = records[next - 1].bytes;
			auto n = std::min(sizeof(T), bytes.size());
			std::memcpy(&record, bytes.data(), n);
			return uint32_t(n);
		}
	};
	SerializationInterface stream;
	SerializationInterface* GetSerializationInterface() { return &stream; }
}

#include "../../src/Features/Skin/Paint/PaintRecords.cpp"
#include "../../src/Serialization.cpp"

int main()
{
	using namespace SkinPaint;
	auto& io = SKSE::stream;
	Serialization::Install();
	assert(!io.id && !io.save);
	assert(RegisterRecords());
	assert(!RegisterRecords());
	Serialization::Install();
	assert(io.id == 0x43534844 && io.save && io.revert && io.load);
	for (int i = 0; i <= 100; i++) {
		for (int part = 0; part < 4; part++) {
			edit.begin(256 + part, i);
			edit.update(i, 100 - i);
			edit.finish(true);
		}
		edit.saved[LayerID{ Part::Tint, unsigned(i) }] = { 100 - i, i };
		edit.saved[LayerID{ Part::Feet, unsigned(i), true }] = { i, 100 - i };
	}
	auto expected = edit.saved;
	edit.begin(256, 0);
	edit.update(88, 99);
	io.save(&io);
	assert(io.records.size() == 606);
	for (auto& record : io.records) assert(record.bytes.size() == 6 && record.version == 1 && record.type == 0x53504E54);
	io.revert(&io);
	assert(edit.saved.empty() && !edit.id && !edit.preview);
	io.load(&io);
	assert(edit.saved == expected);
	edit.begin(256, 0);
	edit.resetMaterial();
	edit.finish(true);
	expected.erase({ Part::Body, 0 });
	io.records.clear();
	io.next = 0;
	io.save(&io);
	assert(io.records.size() == 605);
	io.load(&io);
	assert(edit.saved == expected);

	// Version 2 survives a realignment after load. No runtime token enters the record.
	io.revert(&io);
	const auto texture = TintTexture("paint/red.dds");
	edit.setMasks({ { { 7, 0 }, TintSlot{ 3, 123, 7, texture } } });
	edit.begin(7, 0);
	edit.update(24, 100);
	assert(edit.finish(true) && edit.confirmTint({ { { 7, 0 }, TintSlot{ 3, 123, 7, texture } } }));
	io.records.clear();
	io.next = 0;
	io.save(&io);
	assert(io.records.size() == 1 && io.records[0].version == 2 && io.records[0].bytes.size() == 16);
	io.revert(&io);
	io.load(&io);
	edit.setMasks({ { { 7, 0 }, TintSlot{ 9, 456, 7, texture } }, { { 1, 0 }, TintSlot{ 3, 789, 1, texture } } });
	assert(edit.effective().size() == 1 && edit.effective().at({ Part::Tint, 9 }).metallic == 100);
	const auto valid = io.records.front();
	for (int index : { 8, 10, 12, 13, 14, 15 }) {
		io.records[0] = valid;
		io.records[0].bytes[index] = index == 10 ? 0 : 255;
		io.next = 0;
		io.load(&io);
		assert(edit.saved.empty());
	}

	// Invalid and unrelated records must not block later handlers.
	static unsigned loaded = 0;
	assert(Serialization::Register({ 42, [](auto*) {}, [](auto*, uint32_t, uint32_t) { ++loaded; }, [] {} }));
	io.next = 0;
	constexpr uint32_t paint = 0x53504E54;
	io.records = {
		{ 0x504D4B31, 1, std::vector<uint8_t>(104) },
		{ paint, 2, { 0, 0, 0, 0, 30, 10 } },
		{ paint, 1, { 0, 0, 0, 0, 30 } },
		{ paint, 1, { 0, 16, 0, 0, 30, 10 } },
		{ paint, 1, { 1, 0, 255, 0, 30, 10 } },
		{ paint, 1, { 2, 0, 4, 0, 30, 10 } },
		{ paint, 1, { 3, 0, 5, 1, 30, 10 } },
		{ paint, 1, { 4, 0, 1, 2, 30, 10 } },
		{ paint, 1, { 5, 0, 2, 0, 101, 10 } },
		{ paint, 1, { 6, 0, 3, 0, 30, 255 } },
		{ 42, 1, {} },
		{ paint, 1, { 255, 15, 5, 0, 24, 100 } }
	};
	io.load(&io);
	const Materials boundary{ { { Part::Tint, 4095 }, { 24, 100 } } };
	assert(edit.saved == boundary && loaded == 1);
	std::cout << "Passed CS record routing, versioning, validation, reset and 606-layer round trip\n";
}
