#include "FlickerScope/FlickerScope.h"

#if !defined(CS_RELEASE_PROFILE)

#	include "Testing/Testing.h"

#	include <charconv>
#	include <format>

namespace FlickerScope::Steps
{
	/** @brief An engine colour target by name or RE::RENDER_TARGETS index, -1 for the clean scene, or nothing. */
	std::optional<std::int32_t> SourceOf(std::string_view a_text)
	{
		if (a_text == "clean")
			return -1;
		using T = RE::RENDER_TARGETS::RENDER_TARGET;
		static constexpr std::pair<std::string_view, T> kNames[] = { { "main", T::kMAIN }, { "normal", T::kNORMAL_TAAMASK_SSRMASK }, { "motion", T::kMOTION_VECTOR },
			{ "shadowmask", T::kSHADOW_MASK }, { "sao", T::kSAO }, { "indirect", T::kINDIRECT }, { "vl", T::kVOLUMETRIC_LIGHTING_HALF_RES }, { "ssr", T::kSSR } };
		for (const auto& [name, target] : kNames)
			if (a_text == name)
				return static_cast<std::int32_t>(target);
		std::int32_t index = -1;
		const auto [end, parsed] = std::from_chars(a_text.data(), a_text.data() + a_text.size(), index);
		if (parsed != std::errc{} || end != a_text.data() + a_text.size() || index < 0 || index >= static_cast<std::int32_t>(T::kTOTAL))
			return std::nullopt;
		return index;
	}

	template <class T>
	bool Number(std::string_view a_text, T& a_out)
	{
		const auto [end, parsed] = std::from_chars(a_text.data(), a_text.data() + a_text.size(), a_out);
		return parsed == std::errc{} && end == a_text.data() + a_text.size();
	}

	/**
	* @brief "flicker-scope": `<name>[:source=clean|<target>][:motion=mv|camera|none][:hold=<1-8>][:record][:inject[=<seed>]][:period=<frames>]
	* [:kinds=<bits>][:floor=<f>][:ratio=<f>][:blink=<f>][:area=<n>][:strong=<f>][:minratio=<f>][:isolation=<n>][:warm=<n>][:scale=<f>]`. Starts an instance
	* into <run>/flickerscope/<name>. `record` dumps every readback into features.bin for offline replay; `inject` turns the debug injector on.
	*/
	bool Start(const std::string& a_arg, std::string& a_error)
	{
		std::vector<std::string_view> parts;
		for (std::string_view rest = a_arg; !rest.empty();) {
			const auto colon = rest.find(':');
			parts.push_back(rest.substr(0, colon));
			rest = colon == std::string_view::npos ? std::string_view{} : rest.substr(colon + 1);
		}
		Desc desc;
		if (parts.empty() || parts[0].empty() ||
			!std::ranges::all_of(parts[0], [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; })) {
			a_error = std::format("flicker-scope '{}': expected <name>[:key=value...], a name of letters, digits, '-' and '_'", a_arg);
			return false;
		}
		desc.name = std::string(parts[0]);
		for (std::size_t i = 1; i < parts.size(); ++i) {
			const auto part = parts[i];
			const auto equals = part.find('=');
			const auto key = part.substr(0, equals);
			const auto value = equals == std::string_view::npos ? std::string_view{} : part.substr(equals + 1);
			bool ok = true;
			if (key == "source") {
				const auto source = SourceOf(value);
				ok = source.has_value();
				desc.sourceTarget = source.value_or(-1);
			} else if (key == "motion") {
				ok = value == "mv" || value == "camera" || value == "none";
				desc.motion = value == "camera" ? Motion::Camera : value == "none" ? Motion::None :
				                                                                     Motion::Mv;
			} else if (key == "hold")
				ok = Number(value, desc.maxHold) && desc.maxHold >= 1 && desc.maxHold <= 8;
			else if (key == "record")
				desc.dumpFeatures = true;
			else if (key == "nofingerprint")
				desc.fingerprint = false;
			else if (key == "inject") {
				desc.injector.enabled = true;
				ok = value.empty() || Number(value, desc.injector.seed);
			} else if (key == "period")
				ok = Number(value, desc.injector.period) && desc.injector.period >= 16;
			else if (key == "kinds")
				ok = Number(value, desc.injector.kinds) && desc.injector.kinds >= 1 && desc.injector.kinds <= 31;
			else if (key == "floor")
				ok = Number(value, desc.absFloor) && desc.absFloor > 0.0f;
			else if (key == "ratio")
				ok = Number(value, desc.ratio) && desc.ratio > 0.0f;
			else if (key == "blink")
				ok = Number(value, desc.blinkCap) && desc.blinkCap > 0.0f;
			else if (key == "area")
				ok = Number(value, desc.minArea) && desc.minArea >= 1;
			else if (key == "strong")
				ok = Number(value, desc.strongRatio) && desc.strongRatio > 0.0f;
			else if (key == "minratio")
				ok = Number(value, desc.minRatio) && desc.minRatio >= 1.0f;
			else if (key == "isolation")
				ok = Number(value, desc.isolationFrames);
			else if (key == "warm")
				ok = Number(value, desc.warmFrames);
			else if (key == "scale")
				ok = Number(value, desc.analysisScale) && desc.analysisScale >= 0.125f && desc.analysisScale <= 1.0f;
			else if (key == "depth")
				ok = Number(value, desc.depthTolerance) && desc.depthTolerance > 0.0f;
			else
				ok = false;
			if (!ok) {
				a_error = std::format(
					"flicker-scope '{}': '{}' is no known key=value (source, motion, hold, record, inject, period, kinds, floor, ratio, blink, area, "
					"strong, minratio, isolation, warm, scale, depth)",
					a_arg, part);
				return false;
			}
		}
		auto directory = Testing::RunDirectory();
		directory = (directory.empty() ? logger::log_directory().value_or(std::filesystem::path{}) / "dclf-shots" : directory) / "flickerscope" / desc.name;
		desc.outDir = directory;
		if (!FlickerScope::Start(desc, a_error)) {
			a_error = std::format("flicker-scope '{}': {}", a_arg, a_error);
			return false;
		}
		return true;
	}
}

namespace FlickerScope
{
	void RegisterCommands()
	{
		Testing::RegisterCommand("flicker-scope", Steps::Start);
		Testing::RegisterCommand("flicker-scope-stop", [](const std::string& a_arg, std::string& a_error) { return Stop(a_arg, a_error); });
		// The exit step ends the process: finish every instance's files and report first.
		Testing::RegisterExitReport([] { StopAtExit(); });
	}
}

#endif
