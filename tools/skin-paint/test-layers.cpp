#include "../../src/Features/Skin/Paint/Presets.h"

#include <cassert>
#include <cctype>
#include <fstream>
#include <iostream>

using namespace SkinPaint;

static void TestResolvingTints()
{
	// Remove A while C gains the same texture as A and B. Neither order
	// of the survivors may turn A's material into a fallback for C.
	const TintSlots initial{
		{ { 7, 0 }, TintSlot{ 0, 11, 7, 88 } },
		{ { 7, 1 }, TintSlot{ 1, 22, 7, 88 } },
		{ { 7, 2 }, TintSlot{ 2, 33, 7, 0 } }
	};
	for (bool reverse : { false, true }) {
		const TintSlots live{
			{ { 7, 0 }, TintSlot{ 0, reverse ? 33u : 22u, 7, 88 } },
			{ { 7, 1 }, TintSlot{ 1, reverse ? 22u : 33u, 7, 88 } }
		};
		for (unsigned bits = 0; bits < 8; ++bits) {
			EditSession e;
			e.setMasks(initial);
			for (int i = 0; i < 3; ++i) {
				if (bits & (1u << i)) {
					e.begin(7, i);
					e.update(20 + i, 80 - i);
					assert(e.finish(true) && e.confirmTint(initial));
				}
			}
			e.setMasks(live);
			Materials expected;
			if (bits & 2)
				expected[{ Part::Tint, reverse ? 1u : 0u }] = { 21, 79 };
			if (bits & 4)
				expected[{ Part::Tint, reverse ? 0u : 1u }] = { 22, 78 };
			assert(e.effective() == expected && e.saved.size() == expected.size());
			EditSession restored;
			restored.saved = Presets::Decode({ { Presets::key, Presets::Json::parse(Presets::Encode(e.saved)) } });
			restored.setMasks(live);
			assert(restored.effective() == expected);
		}
	}
}

static void TestMenuReopen()
{
	const TintSlots live{ { { 7, 0 }, TintSlot{ 3, 11, 7, 88 } } };
	for (bool reset : { false, true }) {
		EditSession e;
		e.setMasks(live);
		e.begin(7, 0);
		e.update(17, 93);
		assert(e.finish(true) && e.confirmTint(live));
		e.begin(7, 0);
		if (reset)
			e.resetMaterial();
		else
			e.update(31, 72);
		assert(e.finish(true));
		e.menuChanged(false);
		e.menuChanged(true);
		assert(e.awaitingTint() && e.begin(7, 0) == EditSession::mappingPending);
		auto changed = e;
		assert(e.confirmTint(live));
		assert(e.begin(7, 0) == (reset ? 5050 : 31 * 101 + 72));
		assert(!changed.confirmTint({}) && !changed.awaitingTint());
		changed.setMasks(live);
		assert(changed.begin(7, 0) == 17 * 101 + 93);
		changed.update(1, 2);
		changed.menuChanged(false);
		changed.menuChanged(true);
		assert(!changed.preview && !changed.id && !changed.awaitingTint());
	}
}

static void TestRebuiltTints()
{
	auto list = [](std::initializer_list<unsigned> tokens, Appearance owner = {}) {
		TintSlots slots;
		unsigned i = 0;
		for (auto token : tokens) {
			slots.emplace(TintKey{ 7, i }, TintSlot{ i, token, 7, 88, owner });
			++i;
		}
		return slots;
	};
	// A new tint takes the survivor's old slot. The removed tint's paint
	// must not travel back along the survivor's move.
	{
		EditSession e;
		const auto pair = list({ 1, 2 });
		e.setMasks(pair);
		e.begin(7, 1);
		e.update(24, 100);
		assert(e.finish(true) && e.confirmTint(pair));
		e.setMasks(list({ 3, 1 }));
		assert(e.effective().empty() && e.saved.empty());
	}

	// A longer chain with every combination of empty and painted slots.
	for (unsigned bits = 0; bits < 8; ++bits) {
		EditSession e;
		const auto initial = list({ 1, 2, 3 });
		e.setMasks(initial);
		for (int i = 0; i < 3; ++i) {
			if (!(bits & (1u << i)))
				continue;
			e.begin(7, i);
			e.update(20 + i, 80 - i);
			assert(e.finish(true) && e.confirmTint(initial));
		}
		auto survivors = e.saved;
		std::erase_if(survivors, [](const auto& entry) { return entry.first.slot == 2; });
		e.setMasks(list({ 4, 1, 2 }));
		assert(e.saved.size() == survivors.size());
		assert(e.begin(7, 0) == 5050);
		for (int i = 0; i < 2; ++i)
			assert(e.begin(7, i + 1) == ((bits & (1u << i)) ? (20 + i) * 101 + 80 - i : 5050));
		e.setMasks(initial);
		assert(e.saved == survivors);
	}

	// An unpainted survivor enters a group with a dormant override at its
	// destination. The new group size prevents closing this move as a swap.
	{
		EditSession e;
		const auto pair = list({ 1, 2 });
		e.setMasks(pair);
		e.begin(7, 0);
		e.update(20, 80);
		assert(e.finish(true) && e.confirmTint(pair));
		EditSession restored;
		restored.saved = e.saved;
		auto loading = pair;
		loading.at({ 7, 0 }).binding.texture = 0;
		restored.setMasks(loading);
		assert(restored.effective().empty());
		restored.setMasks(pair);
		assert(restored.effective() == e.effective());

		e.setMasks(list({ 2 }));
		assert(e.effective().empty() && !e.saved.empty());
		e.setMasks(list({ 2, 3 }));
		assert(e.effective().empty() && e.saved.empty());
	}

	for (const Appearance owner : { Appearance{ 1, 0 }, Appearance{ 0, 1 } }) {
		EditSession e;
		const auto initial = list({ 1, 2 });
		e.setMasks(initial);
		e.begin(7, 0);
		e.update(17, 93);
		assert(e.finish(true) && e.confirmTint(initial));
		const auto original = e.saved;
		e.begin(7, 0);
		e.resetMaterial();
		assert(e.finish(true));
		// Even a matching address and texture cannot validate the old draft.
		assert(!e.confirmTint(list({ 1, 2 }, owner)));
		assert(e.saved == original);
		e.begin(7, 0);
		e.update(55, 55);
		assert(e.setMasks(initial));
		assert(!e.finish(true) && e.saved == original);
		e.setMasks(list({ 2, 1 }, owner));
		assert(e.saved == original);
	}
}

static void TestTintIdentity()
{
	const auto red = TintTexture("Textures\\Paint\\Red.dds");
	const auto blue = TintTexture("paint/blue.dds");
	assert(red == TintTexture("paint/red.DDS") && red != blue);
	const TintKey first{ 7, 0 }, second{ 7, 1 };
	auto pair = [&](bool swap, bool duplicate) -> TintSlots {
		return {
			{ first, TintSlot{ 3, swap ? 22u : 11u, 7, swap && !duplicate ? blue : red } },
			{ second, TintSlot{ 8, swap ? 11u : 22u, 7, !swap && !duplicate ? blue : red } }
		};
	};
	const LayerID left{ Part::Tint, 3 }, right{ Part::Tint, 8 };
	for (bool duplicate : { false, true }) {
		EditSession e;
		e.setMasks(pair(false, duplicate));
		for (int i = 0; i < 2; ++i) {
			e.begin(7, i);
			e.update(20 + i, 80 - i);
			assert(e.finish(true) && e.confirmTint(pair(false, duplicate)));
		}
		assert(e.begin(7, 0) == 20 * 101 + 80);
		e.update(99, 99);
		assert(e.finish(true));
		const auto pending = e.effective();
		assert(pending.at(left).roughness == 99 && pending.at(right).roughness == 21);
		assert(!e.confirmTint(pair(true, duplicate)));
		assert(e.effective().at(left).roughness == 21 && e.effective().at(right).roughness == 20);

		e.begin(7, 0);
		e.resetMaterial();
		assert(e.setMasks(pair(false, duplicate)));
		assert(!e.setMasks(pair(false, duplicate)) && !e.finish(true));
		assert(e.effective().at(left).roughness == 20 && e.effective().at(right).roughness == 21);
		const auto json = Presets::Json::parse(Presets::Encode(e.saved));
		assert(json.at("version") == 2);
		EditSession restored;
		restored.saved = Presets::Decode({ { Presets::key, json } });
		assert(restored.saved == e.saved);
		restored.setMasks(pair(!duplicate, duplicate));
		assert(restored.effective().at(left).roughness == (duplicate ? 20 : 21));

		e.setMasks({ { first, TintSlot{ 3, 22, 7, duplicate ? red : blue } } });
		assert(e.effective().size() == 1 && e.effective().at(left).roughness == 21);
		e.setMasks({ { { 8, 0 }, TintSlot{ 3, 22, 8, red } } });
		assert(e.effective().empty() && !e.saved.empty());
	}

	EditSession legacy;
	legacy.saved[left] = { 17, 81 };
	legacy.setMasks(pair(false, false));
	assert(legacy.saved.begin()->first.bound() && HasConfiguredTints(legacy.saved));
	legacy.begin(7, 0);
	legacy.update(12, 33);
	auto absent = pair(false, false);
	absent.at(first).binding.texture = 0;
	assert(!legacy.setMasks(absent));
	assert(legacy.finish(true) && legacy.confirmTint(pair(false, false)));
	legacy.setMasks({ { first, TintSlot{ 8, 33, 7, red } }, { { 4, 0 }, TintSlot{ 3, 44, 4, red } } });
	assert(!legacy.effective().contains(left) && legacy.effective().at(right).roughness == 12);
	legacy.begin(7, 0);
	legacy.resetMaterial();
	assert(legacy.finish(true));
	assert(!legacy.confirmTint({ { first, TintSlot{ 8, 99, 7, red } } }));
	assert(legacy.saved.size() == 1);
	assert(!LayerID::parse("Tint [7:0000000000000001:1:1]"));
	assert(!LayerID::parse("Tint [15:0000000000000001:0:1]"));
}

int main(int argc, char** argv)
{
	TestResolvingTints();
	TestMenuReopen();
	TestRebuiltTints();
	TestTintIdentity();
	EditSession editor;
	assert(editor.begin(128, 0) == EditSession::unsupported);
	assert(editor.begin(7, 0) == EditSession::mappingPending);
	const LayerID tint{ Part::Tint, 12 };
	const LayerID other{ Part::Tint, 15 };
	assert(!editor.setMasks({ { { 7, 0 }, tint } }));
	assert(editor.begin(7, 0) == 5050);
	editor.update(24, 100);
	assert(editor.finish(true));
	assert(editor.saved.empty() && editor.awaitingTint());
	assert((editor.effective().at(tint) == Material{ 24, 100 }));
	assert(editor.begin(7, 0) == EditSession::mappingPending);
	assert(editor.confirmTint({ { { 7, 0 }, tint } }));
	assert(!editor.awaitingTint());
	assert(editor.begin(7, 0) == 2524);
	editor.update(100, 0);
	editor.finish(false);
	assert(editor.begin(7, 0) == 2524);
	assert(HasConfiguredTints(editor.saved));
	editor.resetMaterial();
	assert(editor.effective().empty() && !editor.saved.empty());
	editor.finish(false);
	assert(editor.begin(7, 0) == 2524);
	editor.update(88, 44);
	assert(!editor.setMasks({ { { 7, 0 }, tint }, { { 8, 0 }, other } }));
	assert(editor.preview);
	assert(editor.setMasks({ { { 7, 0 }, other } }));
	editor.finish(true);
	assert(editor.saved.at(tint).roughness == 24 && !editor.saved.contains(other));
	assert(editor.begin(7, 0) == 5050);
	editor.update(35, 76);
	assert(editor.finish(true));
	assert(editor.confirmTint({ { { 7, 0 }, other } }));
	const auto original = editor.saved;

	// Accept before the next collector tick. Neither the old nor the new
	// destination may be touched if the selected key moved or disappeared.
	for (bool reset : { false, true }) {
		for (bool missing : { false, true }) {
			editor.setMasks({ { { 7, 0 }, other } });
			assert(editor.begin(7, 0) == 35 * 101 + 76);
			if (reset)
				editor.resetMaterial();
			else
				editor.update(15, 91);
			assert(editor.finish(true));
			assert(editor.saved == original);
			const auto snapshot = editor.effective();
			if (reset)
				assert(!snapshot.contains(other));
			else
				assert((snapshot.at(other) == Material{ 15, 91 }));
			assert(!editor.confirmTint(missing ? TintSlots{} : TintSlots{ { { 7, 0 }, tint } }));
			assert(!editor.awaitingTint() && editor.saved == original);
		}
	}
	editor.setMasks({ { { 7, 0 }, other } });
	editor.begin(7, 0);
	editor.resetMaterial();
	assert(editor.finish(true));
	editor.invalidate();
	assert(!editor.confirmTint({ { { 7, 0 }, other } }) && editor.saved == original);
	editor.setMasks({ { { 7, 0 }, other } });
	editor.begin(7, 0);
	editor.resetMaterial();
	assert(editor.finish(true));
	assert(editor.begin(256, 0) == 5050);
	assert(editor.confirmTint({ { { 7, 0 }, other }, { { 8, 0 }, tint } }));
	assert(editor.id && editor.id->part == Part::Body);
	editor.finish(false);
	assert(!editor.saved.contains(other) && editor.saved.contains(tint));
	editor.begin(256, 0);
	editor.resetMaterial();
	editor.update(50, 0);
	editor.finish(true);
	assert(editor.saved.contains({ Part::Body, 0 }));
	editor.saved.erase(tint);
	assert(!HasConfiguredTints(editor.saved));
	for (int part = 0; part < 4; ++part) {
		for (int slot = 0; slot < (part == 0 ? 6 : 3); ++slot) {
			assert(editor.begin(256 + part, slot) == 5050);
			editor.update(24 + slot, 100 - part);
			for (unsigned bits = 0; bits < 256; ++bits) {
				unsigned letter = 0;
				auto live = editor.id->name();
				for (auto& c : live) {
					if (std::isalpha(static_cast<unsigned char>(c)))
						c = static_cast<char>((bits >> letter++) & 1 ? std::toupper(c) : std::tolower(c));
				}
				assert(editor.effective().at(LayerID::parse(live).value()) == editor.preview.value());
			}
			editor.finish(true);
		}
	}
	assert(LayerID::parse("Body [ovl0]")->name() == "Body [Ovl0]");
	assert(LayerID::parse("Body [SOvl0]") != LayerID::parse("Body [Ovl0]"));
	assert(LayerID::parse("Hands [OVL01]") == LayerID::parse("Hands [ovl1]"));
	for (auto name : { "Hair [Ovl0]", "Feet [Ovl4096]" })
		assert(!LayerID::parse(name)->editable());
	for (auto name : { "MaleBody", "Hands [Ovl-1]", "Body [Ovl0]x", "Head [Ovl1]", "Body [Ovl]" })
		assert(!LayerID::parse(name));

	using namespace SkinPaint::Presets;
	for (int i = 0; i <= 100; i++) {
		editor.saved[LayerID{ Part::Tint, 12 }] = { i, 100 - i };
		const auto data = Json::parse(Encode(editor.saved));
		assert(Decode(Json{ { key, data } }) == editor.saved);
	}
	assert(Decode(Json::object()).empty());
	auto invalid = Json::parse(Encode(editor.saved));
	invalid["layers"]["Body [Ovl0]"]["metallic"] = 1.01;
	bool rejected = false;
	try {
		Decode(Json{ { key, invalid } });
	} catch (const std::exception&) {
		rejected = true;
	}
	assert(rejected);

	for (int i = 1; i < argc; ++i) {
		std::ifstream stream(argv[i], std::ios::binary);
		assert(stream);
		std::string bytes((std::istreambuf_iterator<char>(stream)), {});
		auto original = Json::parse(bytes);
		original.erase(key);
		auto test = original.dump();
		test.insert(test.size() - 1, ",\"pbrMakeup\":" + Encode(editor.saved));
		auto result = Json::parse(test);
		assert(Decode(result) == editor.saved);
		result.erase(key);
		assert(original == result);
	}
	std::cout << "Passed overlay routing, accept/cancel, preset validation and " << argc - 1 << " external presets\n";
}
