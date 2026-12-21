#include "../../src/Features/Skin/Paint/Presets.h"

#include <cassert>
#include <cctype>
#include <fstream>
#include <iostream>

using namespace SkinPaint;

int main(int argc, char** argv)
{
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
