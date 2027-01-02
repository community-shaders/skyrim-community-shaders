// What a save writes to the user's file: a user's choice must neither get lost nor come back after it was handed back.
#include "Utils/SettingsEdits.h"

#include <cstdio>
#include <string>

using nlohmann::json;
using Util::Settings::EditsToSave;
using Util::Settings::ReleasedEdits;

namespace
{
	int failures = 0;
	void Expect(const json& a_got, const json& a_wanted, const char* a_what)
	{
		if (a_got != a_wanted) {
			std::printf("FAILED: %s: got %s, wanted %s\n", a_what, a_got.dump().c_str(), a_wanted.dump().c_str());
			++failures;
		}
	}

	const json kNone = json::object();
	const json kBase = json::parse(R"({"a":1,"b":2,"group":{"x":1,"y":2}})");

	/** @brief The base with a_changes on top: a feature's settings now. */
	json Now(const char* a_changes)
	{
		json now = kBase;
		Util::Settings::MergeSettings(now, json::parse(a_changes));
		return now;
	}

	json Parse(const char* a_text) { return json::parse(a_text); }
}

int main()
{
	Expect(EditsToSave(kBase, kBase, kNone, {}), kNone, "nothing changed");
	Expect(EditsToSave(Now(R"({"b":3})"), kBase, kNone, {}), Parse(R"({"b":3})"), "a new edit");

	// The user's file holds the edit.
	Expect(EditsToSave(kBase, kBase, Parse(R"({"a":1})"), {}), Parse(R"({"a":1})"), "an edit equal to the base stays");
	Expect(EditsToSave(kBase, kBase, Parse(R"({"a":5})"), {}), Parse(R"({"a":1})"), "an edit the user set back to the default stays, at that value");
	Expect(EditsToSave(Now(R"({"a":6})"), kBase, Parse(R"({"a":5})"), {}), Parse(R"({"a":6})"), "a changed edit has its new value");

	// Handed back: the layers' value shows again, and the file lets the edit go.
	const ReleasedEdits a{ .settings = Parse(R"({"a":1})") };
	Expect(EditsToSave(kBase, kBase, Parse(R"({"a":5,"b":2})"), a), Parse(R"({"b":2})"), "an edit given back is dropped, the others stay");
	Expect(EditsToSave(Now(R"({"a":7})"), kBase, Parse(R"({"a":5})"), a), Parse(R"({"a":7})"), "an edit made after that counts again");
	Expect(EditsToSave(Now(R"({"b":9})"), kBase, Parse(R"({"a":1,"b":3})"), { .all = true }), Parse(R"({"b":9})"), "a whole feature given back keeps only what differs");

	// Groups.
	const json stored = Parse(R"({"group":{"x":1}})");
	Expect(EditsToSave(Now(R"({"group":{"y":3}})"), kBase, stored, {}), Parse(R"({"group":{"x":1,"y":3}})"), "edits of one group join");
	Expect(EditsToSave(Now(R"({"group":{"y":3}})"), kBase, stored, { .settings = stored }), Parse(R"({"group":{"y":3}})"), "one setting of a group given back");
	Expect(EditsToSave(kBase, kBase, stored, { .settings = stored }), kNone, "a group left empty goes");

	// A feature that neither the defaults nor the file know, and a setting the feature no longer has.
	Expect(EditsToSave(kBase, kNone, kNone, {}), kBase, "without a base every setting is an edit");
	Expect(EditsToSave(kBase, kBase, Parse(R"({"gone":4})"), {}), kNone, "a setting the feature no longer has is dropped");

	// JSON holds doubles, the features floats.
	Expect(EditsToSave(Parse(R"({"f":0.10000000149011612})"), Parse(R"({"f":0.1})"), kNone, {}), kNone, "a float's noise is no edit");

	if (!failures)
		std::printf("all passed\n");
	return failures ? 1 : 0;
}
