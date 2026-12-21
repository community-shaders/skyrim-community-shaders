#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <string_view>
#include <thread>
#include <vector>

// Standalone test translation unit. Substitute the SKSE stream, tint lookup and logger.
namespace logger
{
	unsigned pendingWarnings = 0;
	void warn(const char* message)
	{
		assert(std::string_view(message).find("Tint validation is still pending") != std::string_view::npos);
		++pendingWarnings;
	}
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

static SkinPaint::TintSlots live;
static unsigned conflicts = 0;
void SkinPaint::Picker::NotifyTintChange()
{
	assert(std::this_thread::get_id() == collectorThread);
	++conflicts;
}

SkinPaint::TintSlots SkinPaint::ReadTintSlots()
{
	assert(std::this_thread::get_id() == collectorThread);
	return live;
}

static void TestImmediateSave()
{
	using namespace SkinPaint;
	auto& io = SKSE::stream;
	collectorThread = std::this_thread::get_id();
	const TintSlots initial{ { { 7, 0 }, TintSlot{ 3, 123, 7, 88 } } };
	const LayerID binding{ Part::Tint, 0, false, 7, 1, 88 };
	for (bool worker : { false, true }) {
		for (bool reset : { false, true }) {
			for (bool changed : { false, true }) {
				io.revert(&io);
				io.records.clear();
				io.next = 0;
				live = initial;
				edit.setMasks(live);
				edit.saved[binding] = { 17, 93 };
				const auto original = edit.saved;
				edit.begin(7, 0);
				if (reset)
					edit.resetMaterial();
				else
					edit.update(24, 100);
				assert(edit.finish(true));
				if (changed) {
					live.at({ 7, 0 }).object = 456;
					if (worker)
						assert(edit.setMasks(live));
				}
				if (worker) {
					Serialization::PrepareSave();
					const auto prepared = edit.saved;
					std::thread([&] { io.save(&io); }).join();
					assert(!edit.awaitingTint() && edit.saved == prepared);
					assert(!edit.confirmTint(live));
				} else {
					io.save(&io);
					assert(edit.saved == original && edit.awaitingTint());
					assert(edit.confirmTint(live) == !changed);
				}
				const auto confirmed = edit.saved;
				if (changed)
					assert(confirmed == original);
				else if (reset)
					assert(confirmed.empty());
				else
					assert((confirmed.at(binding) == Material{ 24, 100 }));
				io.load(&io);
				assert(edit.saved == confirmed);
			}
		}
	}
	assert(logger::pendingWarnings == 0 && conflicts == 0);
	// The collector has not seen the substitution. The pre-save message
	// must check the live object even when the writer runs elsewhere.
	for (bool prepareOnWorker : { false, true }) {
		for (bool reset : { false, true }) {
			io.revert(&io);
			io.records.clear();
			io.next = 0;
			live = initial;
			edit.setMasks(live);
			edit.saved[binding] = { 17, 93 };
			const auto original = edit.saved;
			edit.begin(7, 0);
			if (reset)
				edit.resetMaterial();
			else
				edit.update(24, 100);
			assert(edit.finish(true));
			live.at({ 7, 0 }).object = 456;
			if (!prepareOnWorker)
				Serialization::PrepareSave();
			std::thread([&] {
				if (prepareOnWorker)
					Serialization::PrepareSave();
				io.save(&io);
			}).join();
			assert(edit.awaitingTint() == prepareOnWorker);
			ConfirmTint();
			assert(edit.saved == original && !edit.awaitingTint());
			io.load(&io);
			assert(edit.saved == original);
		}
	}
	assert(logger::pendingWarnings == 2 && conflicts == 4);

	// Neither callback can inspect the player here. Only the confirmed
	// material belongs in this file, and the pending edit must stay live.
	io.records.clear();
	io.next = 0;
	live = initial;
	edit.setMasks(live);
	const auto previous = edit.saved;
	edit.begin(7, 0);
	edit.update(32, 67);
	assert(edit.finish(true));
	std::thread([&] {
		Serialization::PrepareSave();
		io.save(&io);
	}).join();
	assert(edit.awaitingTint() && edit.saved == previous && logger::pendingWarnings == 3);
	ConfirmTint();
	assert((edit.saved.at(binding) == Material{ 32, 67 }));
	io.load(&io);
	assert(edit.saved == previous && conflicts == 4);
	io.revert(&io);
	io.records.clear();
	io.next = 0;
}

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
	TestImmediateSave();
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
	return 0;
}
