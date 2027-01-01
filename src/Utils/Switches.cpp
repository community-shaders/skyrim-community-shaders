#include "Utils/Switches.h"

#include "Utils/SwitchRegistry.h"

#include <ShlObj.h>
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>

namespace Switches
{
	namespace
	{
		std::string Trimmed(std::string a_text)
		{
			while (!a_text.empty() && (a_text.back() == '\r' || a_text.back() == ' ' || a_text.back() == '\t'))
				a_text.pop_back();
			const auto first = a_text.find_first_not_of(" \t");
			return first == std::string::npos ? std::string() : a_text.substr(first);
		}

		/** @brief The variable's whole value as UTF-8, however long. nullopt when unset; an empty value is set. */
		std::optional<std::string> ReadEnvironment(const std::string& a_name)
		{
			std::wstring name(a_name.begin(), a_name.end());  // switch names are ASCII
			std::wstring value(256, L'\0');
			for (int attempt = 0; attempt < 4; ++attempt) {
				SetLastError(ERROR_SUCCESS);
				const DWORD length = GetEnvironmentVariableW(name.c_str(), value.data(), static_cast<DWORD>(value.size()));
				if (length == 0)
					return GetLastError() == ERROR_ENVVAR_NOT_FOUND ? std::nullopt : std::optional<std::string>(std::string());
				if (length < value.size()) {
					value.resize(length);
					const int bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
					std::string text(static_cast<std::size_t>(bytes), '\0');
					WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), text.data(), bytes, nullptr, nullptr);
					return text;
				}
				// Too small. length is the size it needs with the terminator, and the value may change between calls.
				value.assign(length, L'\0');
			}
			logger::warn("[Switches] {} kept changing size while it was read; it is treated as unset", a_name);
			return std::nullopt;
		}

		/** @brief Sets a variable for the C runtime, whose std::getenv reads a copy of its own, and for Win32. a_value is UTF-8. */
		void WriteEnvironment(const std::string& a_name, std::string_view a_value)
		{
			const std::wstring name(a_name.begin(), a_name.end());  // switch names are ASCII
			const auto value = stl::utf8_to_utf16(a_value).value_or(std::wstring());
			_wputenv_s(name.c_str(), value.c_str());
			// Second, as the C runtime removes a variable that gets an empty value.
			SetEnvironmentVariableW(name.c_str(), value.c_str());
		}

		bool InEnvironment(const std::string& a_name)
		{
			return GetEnvironmentVariableA(a_name.c_str(), nullptr, 0) != 0;
		}

		/** @brief Writes a file's variables into the environment, except those that are set already. Returns every name in the file. */
		std::vector<std::string> ApplyFile(const char* a_file)
		{
			std::vector<std::string> names;
			const auto directory = Directory();
			if (directory.empty())
				return names;
			std::ifstream stream(directory / a_file);
			std::string line;
			while (std::getline(stream, line)) {
				line = Trimmed(std::move(line));
				const auto equals = line.find('=');
				if (line.starts_with('#') || line.starts_with(';') || equals == std::string::npos)
					continue;
				auto name = Trimmed(line.substr(0, equals));
				if (name.empty())
					continue;
				const auto value = Trimmed(line.substr(equals + 1));
				if (InEnvironment(name)) {
					logger::info("[Switches] {} is already set; ignoring {}'s value", name, a_file);
				} else {
					WriteEnvironment(name, value);
					logger::info("[Switches] {}={} (from {})", name, value, a_file);
				}
				names.push_back(std::move(name));
			}
			return names;
		}

		struct State
		{
			std::mutex mutex;
			std::map<std::string, std::optional<std::string>, std::less<>> values;  // every switch read or set, as first read
			std::vector<std::string> iniNames;
		};

		State& Get()
		{
			static State state;
			return state;
		}
	}

	std::optional<std::string> Find(std::string_view a_name)
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		if (const auto found = state.values.find(a_name); found != state.values.end())
			return found->second;
		std::string name(a_name);
		SwitchRegistry::NoteRead(name);
		auto value = ReadEnvironment(name);
#if defined(CS_RELEASE_PROFILE)
		if (const auto* row = SwitchRegistry::Find(name); value && row && row->kind == SwitchRegistry::Kind::Test) {
			logger::warn("[Switches] {} is a test switch, which Release builds ignore", name);
			value = std::nullopt;
		}
#endif
		state.values.emplace(std::move(name), value);
		return value;
	}

	std::string Value(std::string_view a_name)
	{
		return Find(a_name).value_or(std::string());
	}

	bool IsSet(std::string_view a_name)
	{
		return !Value(a_name).empty();
	}

	bool Equals(std::string_view a_name, std::string_view a_value)
	{
		return Value(a_name) == a_value;
	}

	bool EqualsNoCase(std::string_view a_name, std::string_view a_value)
	{
		constexpr auto lower = [](char a_char) { return std::tolower(static_cast<unsigned char>(a_char)); };
		return std::ranges::equal(Value(a_name), a_value, {}, lower, lower);
	}

	std::uint64_t Number(std::string_view a_name, std::uint64_t a_default)
	{
		const auto value = Value(a_name);
		std::uint64_t number = 0;
		const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
		if (error == std::errc() && end == value.data() + value.size())
			return number;
		if (!value.empty())
			logger::warn("[Switches] {}={} is not a whole number; {} is used", a_name, value, a_default);
		return a_default;
	}

	std::vector<std::string> List(std::string_view a_name)
	{
		std::vector<std::string> items;
		const auto value = Value(a_name);
		for (const auto part : std::views::split(value, ',')) {
			if (auto item = Trimmed(std::string(part.begin(), part.end())); !item.empty())
				items.push_back(std::move(item));
		}
		return items;
	}

	std::filesystem::path Path(std::string_view a_name)
	{
		const auto value = Value(a_name);
		return std::filesystem::path(std::u8string(value.begin(), value.end()));
	}

	void Set(std::string_view a_name, std::string_view a_value)
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		std::string name(a_name);
		SwitchRegistry::NoteRead(name);
		WriteEnvironment(name, a_value);
		state.values.insert_or_assign(std::move(name), std::string(a_value));
	}

	void SetForCS(std::string_view a_name, std::string_view a_value)
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		std::string name(a_name);
		SwitchRegistry::NoteRead(name);
		state.values.insert_or_assign(std::move(name), std::string(a_value));
	}

	std::filesystem::path Directory()
	{
		return logger::log_directory().value_or(std::filesystem::path{});
	}

	void ApplyEnvironmentFile()
	{
		{
			// A switch keeps the value it had when first read, so one read before this ignores the file.
			auto& state = Get();
			std::scoped_lock lock(state.mutex);
			for (const auto& [name, value] : state.values)
				logger::error("[Switches] {} was read before CommunityShaders.env", name);
		}
		ApplyFile("CommunityShaders.env");
	}

	void ApplyIniFile()
	{
		auto names = ApplyFile("CommunityShaders-DCLF.ini");
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		state.iniNames = std::move(names);
	}

	std::vector<std::string> IniNames()
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		return state.iniNames;
	}
}
