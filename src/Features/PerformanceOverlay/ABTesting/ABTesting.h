#pragma once
#include "Utils/FileSystem.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <vector>

/** @brief The frame times an A/B test sampled: variant A is the saved configuration (USER), B the tested one (TEST). */
struct ABResults
{
	struct Sample
	{
		float frameMs = 0.0f;
		float passesMs = 0.0f;  // the GPU time of our passes
	};
	struct Variant
	{
		std::vector<Sample> samples;
		std::uint32_t excluded = 0;
		float seconds = 0.0f;
	};
	Variant a, b;

	/** @brief Takes a frame, or only counts it when it is an outlier: a shader compile or the settings' load at a swap. */
	void Add(Variant& a_variant, Sample a_sample);

private:
	std::vector<float> recent;  // the last frame times of both variants, outliers included
};

/**
 * @brief Compares two configurations: swaps between them every few seconds and samples each one's frame times.
 * Both are kept in memory, so a swap doesn't read a file.
 */
class ABTestingManager
{
public:
	static ABTestingManager* GetSingleton();

	bool IsEnabled() const { return enabled; }

	/** @brief Once a drawn frame: swaps the variants when their time is over, and samples the frame. */
	void Update();

	/** @brief The interval slider, which starts and ends the test. */
	void DrawSettingsUI();

	/** @brief The small window with the variant in use, its remaining time and what the two differ in. */
	void DrawOverlayUI();

	/** @brief The comparison, inside the performance overlay's window. Nothing until both variants have samples. */
	void DrawResults();

private:
	/** @brief Tests the current settings (B) against the saved ones (A), starting with B. */
	void Enable();
	/** @brief Ends the test and goes back to the settings it started with (B). */
	void Disable();
	void Use(bool a_test);
	void Summarise();
	float SecondsLeft() const;

	int interval = 0;  // seconds a variant runs, 0 while off
	bool enabled = false;
	bool usingTest = false;
	std::int64_t lastSwap = 0;  // Util::ClockTicks

	nlohmann::json userSettings;
	nlohmann::json testSettings;
	std::vector<SettingsDiffEntry> differences;

	ABResults results;

	struct Summary
	{
		struct Times
		{
			float meanA = 0.0f, meanB = 0.0f;
			float medianA = 0.0f, medianB = 0.0f;
		};
		Times passes;
		Times frame;
		std::uint32_t valid = 0;
		std::uint32_t excluded = 0;
		float seconds = 0.0f;
	};
	/// Made at each swap and at the end, so the frames in between don't pay for it.
	std::optional<Summary> summary;
	bool showDifferences = false;
};
