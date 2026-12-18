#include "Utils/Switches.h"

#include "Testing/SwitchRegistry.h"

#include <ShlObj.h>
#include <Windows.h>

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
		constexpr const char* kFileName = "CommunityShaders-DCLF.ini";

		std::string Trimmed(std::string a_text)
		{
			while (!a_text.empty() && (a_text.back() == '\r' || a_text.back() == ' ' || a_text.back() == '\t'))
				a_text.pop_back();
			const auto first = a_text.find_first_not_of(" \t");
			return first == std::string::npos ? std::string() : a_text.substr(first);
		}

		/** @brief Calls a_line(name, value) for each NAME=value line; blank lines and lines starting with a_comments are skipped. */
		template <class Line>
		void ReadLines(const std::filesystem::path& a_path, std::string_view a_comments, Line&& a_line)
		{
			std::ifstream stream(a_path);
			if (!stream)
				return;
			std::string line;
			while (std::getline(stream, line)) {
				line = Trimmed(std::move(line));
				if (line.empty() || a_comments.find(line.front()) != std::string_view::npos)
					continue;
				const auto equals = line.find('=');
				if (equals == std::string::npos)
					continue;
				auto name = Trimmed(line.substr(0, equals));
				if (!name.empty())
					a_line(std::move(name), line.substr(equals + 1));
			}
		}

		/** @brief The switches file, read once, on first use. */
		const std::map<std::string, std::string, std::less<>>& File()
		{
			static const auto file = [] {
				std::map<std::string, std::string, std::less<>> values;
				if (const auto directory = Directory(); !directory.empty())
					ReadLines(directory / kFileName, ";#", [&](std::string a_name, std::string a_value) { values[std::move(a_name)] = std::move(a_value); });
				return values;
			}();
			return file;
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

		/** @brief Sets a variable in both copies of the environment: Win32's and the C runtime's (std::getenv reads its own). */
		void WriteEnvironment(const std::string& a_name, const std::string& a_value)
		{
			SetEnvironmentVariableA(a_name.c_str(), a_value.c_str());
			_putenv_s(a_name.c_str(), a_value.c_str());
		}

		struct State
		{
			std::mutex mutex;
			std::map<std::string, std::optional<std::string>, std::less<>> values;  // every switch read or set, as first read
			std::map<std::string, std::string, std::less<>> overrides;  // SetFileValue's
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
		Testing::SwitchRegistry::NoteRead(name);
		auto value = ReadEnvironment(name);
		if (!value) {
			if (const auto found = state.overrides.find(name); found != state.overrides.end())
				value = found->second;
			else if (const auto inFile = File().find(name); inFile != File().end())
				value = inFile->second;
		}
#if defined(CS_RELEASE_PROFILE)
		// Release builds take no lab test hooks: a switch the table marks as a test reads as unset.
		if (const auto* row = Testing::SwitchRegistry::Find(name); value && row && row->kind == Testing::SwitchRegistry::Kind::Test) {
			logger::warn("[Switches] {} is a lab test switch, which Release builds ignore", name);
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
		const auto value = Value(a_name);
		if (value.size() != a_value.size())
			return false;
		for (std::size_t i = 0; i < value.size(); ++i)
			if (std::tolower(static_cast<unsigned char>(value[i])) != std::tolower(static_cast<unsigned char>(a_value[i])))
				return false;
		return true;
	}

	std::uint64_t Number(std::string_view a_name, std::uint64_t a_default)
	{
		const auto value = Value(a_name);
		std::uint64_t number = 0;
		const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
		return error == std::errc() && end != value.data() ? number : a_default;
	}

	std::vector<std::string> List(std::string_view a_name)
	{
		std::vector<std::string> items;
		const auto value = Value(a_name);
		for (const auto part : std::views::split(value, ',')) {
			std::string_view item(part.begin(), part.end());
			while (!item.empty() && std::isspace(static_cast<unsigned char>(item.front())))
				item.remove_prefix(1);
			while (!item.empty() && std::isspace(static_cast<unsigned char>(item.back())))
				item.remove_suffix(1);
			if (!item.empty())
				items.emplace_back(item);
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
		Testing::SwitchRegistry::NoteRead(name);
		WriteEnvironment(name, std::string(a_value));
		state.values.insert_or_assign(std::move(name), std::string(a_value));
	}

	bool SetUnlessInEnvironment(std::string_view a_name, std::string_view a_value)
	{
		if (GetEnvironmentVariableA(std::string(a_name).c_str(), nullptr, 0) != 0)
			return false;
		Set(a_name, a_value);
		return true;
	}

	std::filesystem::path Directory()
	{
		PWSTR documents = nullptr;
		if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &documents)))
			return {};
		std::filesystem::path path(documents);
		CoTaskMemFree(documents);
		return path / L"My Games" / L"Skyrim Special Edition" / L"SKSE";
	}

	void ApplyEnvironmentFile()
	{
		const auto directory = Directory();
		if (directory.empty())
			return;
		ReadLines(directory / "CommunityShaders.env", "#", [](std::string a_name, std::string a_value) {
			a_value = Trimmed(std::move(a_value));
			if (SetUnlessInEnvironment(a_name, a_value))
				logger::info("[Switches] {}={} (from CommunityShaders.env)", a_name, a_value);
			else
				logger::info("[Switches] {} is already set by the environment; ignoring CommunityShaders.env's value", a_name);
		});
	}

	void SetFileValue(std::string_view a_name, std::string_view a_value)
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		state.overrides.insert_or_assign(std::string(a_name), std::string(a_value));
	}

	std::vector<std::string> FileNames()
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		std::vector<std::string> names;
		for (const auto& [name, value] : File())
			names.push_back(name);
		for (const auto& [name, value] : state.overrides)
			if (!File().contains(name))
				names.push_back(name);
		return names;
	}
}
