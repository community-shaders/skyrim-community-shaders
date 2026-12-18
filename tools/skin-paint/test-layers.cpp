#include "../../src/Features/Skin/Runtime/PaintLayers.h"

#include <cassert>
#include <cctype>
#include <fstream>
#include <iostream>

using namespace SkinPaint;

int main(int argc, char** argv)
{
	EditSession editor;
	editor.masks[{ 7, 0 }] = "Tint [12]";
	assert(editor.begin(7, 0) == 5050);
	editor.update(24, 100);
	editor.finish(true);
	assert(editor.begin(7, 0) == 2524);
	editor.update(100, 0);
	editor.finish(false);
	assert(editor.begin(7, 0) == 2524);
	for (int part = 0; part < 4; ++part) {
		for (int slot = 0; slot < (part == 0 ? 6 : 3); ++slot) {
			assert(editor.begin(256 + part, slot) == 5050);
			editor.update(24 + slot, 100 - part);
			for (unsigned bits = 0; bits < 256; ++bits) {
				unsigned letter = 0;
				auto live = editor.id;
				for (auto& c : live) {
					if (std::isalpha(static_cast<unsigned char>(c)))
						c = static_cast<char>((bits >> letter++) & 1 ? std::toupper(c) : std::tolower(c));
				}
				assert(editor.effective().at(OverlayKey(live)) == editor.preview.value());
			}
			editor.finish(true);
		}
	}
	assert(OverlayKey("Body [ovl0]") == "Body [Ovl0]");
	assert(OverlayKey("Body [SOvl0]") != "Body [Ovl0]");
	for (auto name : { "MaleBody", "Hands [Ovl-1]", "Feet [Ovl4096]", "Body [Ovl0]x", "Head [Ovl1]" })
		assert(OverlayKey(name).empty());

	using namespace SkinPaint::Presets;
	for (int i = 0; i <= 100; i++) {
		editor.saved["Tint [12]"] = { i, 100 - i };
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
