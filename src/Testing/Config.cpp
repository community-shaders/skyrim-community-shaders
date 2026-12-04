// The test configuration: CommunityShaders-Test.json read at load, its switches checked and applied.
#include "Testing/Internal.h"
#include "Testing/SwitchRegistry.h"

#include "Feature.h"
#include "Utils/Switches.h"

#include <fstream>

namespace Testing
{
	namespace
	{
		/** @brief A JSON value as a switch value: strings as they are, booleans as 1 or 0, numbers as written. */
		std::string SwitchText(const json& a_value)
		{
			if (a_value.is_string())
				return a_value.get<std::string>();
			if (a_value.is_boolean())
				return a_value.get<bool>() ? "1" : "0";
			if (a_value.is_number_integer())
				return std::to_string(a_value.get<std::int64_t>());
			if (a_value.is_number())
				return fmt::format("{}", a_value.get<double>());
			return a_value.dump();
		}

		std::vector<std::string> Strings(const json& a_value, std::string_view a_key, std::vector<std::string>& a_errors)
		{
			std::vector<std::string> items;
			if (a_value.is_null())
				return items;
			if (!a_value.is_array()) {
				a_errors.push_back(fmt::format("'{}' is not a list", a_key));
				return items;
			}
			for (const auto& item : a_value) {
				if (item.is_string())
					items.push_back(item.get<std::string>());
				else
					a_errors.push_back(fmt::format("'{}' holds a value that is not a string", a_key));
			}
			return items;
		}

#if !defined(CS_RELEASE_PROFILE)
		double Seconds(const json& a_object, const char* a_key, double a_default)
		{
			const auto found = a_object.find(a_key);
			return found != a_object.end() && found->is_number() ? found->get<double>() : a_default;
		}

		/** @brief The configuration's non-switch parts: game, timeouts, steps, expect. a_errors collects what is malformed. */
		void ParseRun(const json& a_document, Config& a_config, std::vector<std::string>& a_errors)
		{
			a_config.name = a_document.value("name", std::string{});
			a_config.runId = a_document.value("run_id", std::string{});
			a_config.runDir = std::filesystem::path(a_document.value("run_dir", std::string{}));
			if (const auto game = a_document.find("game"); game != a_document.end() && game->is_object()) {
				a_config.save = game->value("save", std::string{});
				a_config.cell = game->value("cell", std::string{});
			}
			if (const auto timeouts = a_document.find("timeouts"); timeouts != a_document.end() && timeouts->is_object()) {
				a_config.launchTimeout = Seconds(*timeouts, "launch", a_config.launchTimeout);
				a_config.compileTimeout = Seconds(*timeouts, "compile", a_config.compileTimeout);
				a_config.loadTimeout = Seconds(*timeouts, "load", a_config.loadTimeout);
				a_config.stepWait = Seconds(*timeouts, "step_wait", a_config.stepWait);
			}
			if (const auto steps = a_document.find("steps"); steps != a_document.end()) {
				if (!steps->is_array())
					a_errors.push_back("'steps' is not a list");
				else
					for (const auto& item : *steps) {
						if (!item.is_object()) {
							a_errors.push_back("a step is not a table");
							continue;
						}
						Step step;
						step.at = item.value("at", std::string("previous"));
						step.frames = item.value("frames", 0u);
						step.command = item.value("do", std::string{});
						step.arg = item.contains("arg") ? SwitchText(item["arg"]) : std::string{};
						step.wait = item.value("wait", std::string{});
						step.waitSeconds = Seconds(item, "wait_s", 0.0);
						step.awaitCondition = item.value("await", std::string{});
						if (!step.awaitCondition.empty() && step.awaitCondition != "adopted")
							a_errors.push_back(fmt::format("step {}: 'await' = '{}' is not adopted", a_config.steps.size(), step.awaitCondition));
						if (step.at != "previous" && !IsMilestone(step.at))
							a_errors.push_back(fmt::format("step {}: 'at' = '{}' is no milestone", a_config.steps.size(), step.at));
						if (step.command.empty() && step.wait.empty() && step.awaitCondition.empty())
							a_errors.push_back(fmt::format("step {}: neither 'do' nor 'wait'", a_config.steps.size()));
						a_config.steps.push_back(std::move(step));
					}
			}
			if (const auto expect = a_document.find("expect"); expect != a_document.end() && expect->is_object()) {
				a_config.expectReach = expect->value("reach", std::string{});
				if (!a_config.expectReach.empty() && !IsMilestone(a_config.expectReach))
					a_errors.push_back(fmt::format("expect.reach = '{}' is no milestone", a_config.expectReach));
				a_config.expectShots = Strings(expect->value("shots", json()), "expect.shots", a_errors);
				a_config.expectNoLog = Strings(expect->value("no_log", json()), "expect.no_log", a_errors);
				if (const auto live = expect->find("live_frames"); live != expect->end()) {
					if (live->is_number_unsigned())
						a_config.expectLiveFrames = live->get<std::uint32_t>();
					else if (!(live->is_number_integer() && live->get<std::int64_t>() == 0))
						a_errors.push_back("expect.live_frames is not a whole number of at least 0");
				}
			}
		}

#endif

		std::string Join(const std::vector<std::string>& a_items)
		{
			std::string text;
			for (const auto& item : a_items)
				text += (text.empty() ? "" : ", ") + item;
			return text;
		}

		// The names that could not be checked at load (DCLF's feature switches), with what they were checked as.
		std::vector<std::string> uncheckedAtLoad;
	}

	void ApplySwitches(const json& a_document)
	{
		auto& run = Run();
		std::vector<std::string> errors;

		// env: the real environment wins.
		std::size_t applied = 0;
		if (const auto env = a_document.find("env"); env != a_document.end()) {
			if (!env->is_object())
				errors.push_back("'env' is not a table");
			else
				for (const auto& [name, value] : env->items()) {
					switch (SwitchRegistry::Check(name)) {
					case SwitchRegistry::Known::No:
						run.unknown.push_back(name);
						logger::error("[TEST] config: unknown switch {}; not applied", name);
						continue;
					case SwitchRegistry::Known::Unchecked:
						uncheckedAtLoad.push_back(name);
						break;
					default:
						break;
					}
					const auto text = SwitchText(value);
					if (!Switches::SetUnlessInEnvironment(name, text)) {
						logger::info("[TEST] config: {} is already set by the environment; the config's '{}' is ignored", name, text);
						continue;
					}
					logger::info("[TEST] config: {}={}", name, text);
					++applied;
				}
		}

		// dclf_ini: served as though CommunityShaders-DCLF.ini set it.
		if (const auto ini = a_document.find("dclf_ini"); ini != a_document.end()) {
			if (!ini->is_object())
				errors.push_back("'dclf_ini' is not a table");
			else
				for (const auto& [name, value] : ini->items()) {
					const auto known = SwitchRegistry::Check(name);
					if (known == SwitchRegistry::Known::No) {
						run.unknown.push_back(name);
						logger::error("[TEST] config: unknown switch {} in dclf_ini; not applied", name);
						continue;
					}
					if (known == SwitchRegistry::Known::Unchecked)
						uncheckedAtLoad.push_back(name);
					::Switches::SetFileValue(name, SwitchText(value));
					logger::info("[TEST] config: {}={} (dclf_ini)", name, SwitchText(value));
					++applied;
				}
		}

		// The features turned off and on join CS_DISABLE_FEATURES and CS_ENABLE_FEATURES, which State reads at its first feature check.
		const auto joinFeatures = [&](const char* a_key, const char* a_switch) {
			std::vector<std::string> named;
			for (const auto& feature : Strings(a_document.value(a_key, json()), a_key, errors)) {
				const auto& list = Feature::GetFeatureList();
				const bool known = std::ranges::any_of(list, [&](Feature* a_feature) { return a_feature && a_feature->GetShortName() == feature; });
				if (!known) {
					run.unknown.push_back("features." + feature);
					logger::error("[TEST] config: no feature has the short name {}", feature);
					continue;
				}
				named.push_back(feature);
			}
			if (!named.empty()) {
				std::string list = Switches::Value(a_switch);
				for (const auto& feature : named)
					list += (list.empty() ? "" : ",") + feature;
				Switches::Set(a_switch, list);
			}
			return named;
		};
		const auto featuresOff = joinFeatures("features_disabled", "CS_DISABLE_FEATURES");
		const auto featuresOn = joinFeatures("features_enabled", "CS_ENABLE_FEATURES");

		run.applied = applied;
		run.config.featuresDisabled = featuresOff;
		run.config.featuresEnabled = featuresOn;
		run.unchecked = uncheckedAtLoad;
		for (const auto& error : errors)
			logger::error("[TEST] config: {}", error);
		logger::info("[TEST] config '{}' applied: {} switches, {} features off, {} on{}{}", run.config.name, applied, featuresOff.size(), featuresOn.size(),
			run.unknown.empty() ? "" : fmt::format(", {} unknown ({})", run.unknown.size(), Join(run.unknown)),
			uncheckedAtLoad.empty() ? "" : fmt::format(", {} checked once DCLF installs ({})", uncheckedAtLoad.size(), Join(uncheckedAtLoad)));
		if (!run.unknown.empty())
			errors.push_back(fmt::format("unknown names: {}", Join(run.unknown)));
		if (!errors.empty())
			NoteConfigError(Join(errors));
	}

	void RecheckSwitches()
	{
		auto& run = Run();
		std::vector<std::string> unknown, unchecked;
		for (const auto& name : uncheckedAtLoad) {
			const auto known = SwitchRegistry::Check(name);
			if (known == SwitchRegistry::Known::No)
				unknown.push_back(name);
			else if (known == SwitchRegistry::Known::Unchecked)
				unchecked.push_back(name);
		}
		{
			std::scoped_lock lock(run.mutex);
			run.unchecked = unchecked;
			for (const auto& name : unknown)
				run.unknown.push_back(name);
		}
		if (!unchecked.empty())
			logger::warn("[TEST] config: DCLF did not install, so these were not checked: {}", Join(unchecked));
		if (!unknown.empty()) {
			logger::error("[TEST] config: unknown switches: {}", Join(unknown));
			NoteConfigError(fmt::format("unknown names: {}", Join(unknown)));
		}
		uncheckedAtLoad.clear();
	}

	void LoadConfig()
	{
		auto& run = Run();
		run.start = std::chrono::steady_clock::now();
#if !defined(CS_RELEASE_PROFILE)
		const auto path = ::Switches::Directory() / "CommunityShaders-Test.json";
		std::ifstream file(path);
		if (!file)
			return;
		{
			std::scoped_lock lock(run.mutex);
			run.configured = true;
			RecordMilestone("plugin", 0);
		}
		json document;
		try {
			document = json::parse(file);
		} catch (const std::exception& e) {
			logger::error("[TEST] {} is not valid JSON: {}", path.filename().string(), e.what());
			NoteConfigError(fmt::format("malformed configuration: {}", e.what()));
			StartStatusThread();
			return;
		}
		if (!document.is_object() || document.value("version", 0) != 1) {
			logger::error("[TEST] {}: not a version 1 configuration", path.filename().string());
			NoteConfigError("malformed configuration: not version 1");
			StartStatusThread();
			return;
		}
		std::vector<std::string> errors;
		{
			std::scoped_lock lock(run.mutex);
			ParseRun(document, run.config, errors);
		}
		logger::info("[TEST] test run '{}' (run {}), {} steps, results in {}", run.config.name, run.config.runId, run.config.steps.size(), run.config.runDir.string());
		ApplySwitches(document);
		for (const auto& error : errors)
			logger::error("[TEST] config: {}", error);
		if (!errors.empty())
			NoteConfigError(fmt::format("malformed configuration: {}", Join(errors)));
		if (!run.config.runDir.empty()) {
			std::error_code error;
			std::filesystem::create_directories(run.config.runDir / "shots", error);
		}
		StartStatusThread();
#endif
	}
}
