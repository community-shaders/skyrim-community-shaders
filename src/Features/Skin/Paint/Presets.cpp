#include "Presets.h"

#include <Windows.h>
#include <array>
#include <filesystem>
#include <fstream>

namespace SkinPaint::Presets
{
	namespace fs = std::filesystem;
	static fs::path checkedPath(const std::string& raw)
	{
		Check(!raw.empty() && raw.size() <= 2048 && raw.find('\0') == raw.npos, "Invalid path");
		auto path = fs::path(std::u8string(raw.begin(), raw.end()));
		for (const auto& part : path.relative_path()) {
			const auto& s = part.native();
			Check(s != L".." && s.find(L':') == s.npos && !s.ends_with(L' ') && (!s.ends_with(L'.') || s == L"."), "Invalid path component");
		}
		path = fs::absolute(path).lexically_normal();
		auto root = fs::absolute(L"Data\\SKSE\\Plugins\\CharGen\\Presets").lexically_normal();
		auto it = path.begin();
		for (auto& part : root) {
			Check(it != path.end() && !_wcsicmp(it->c_str(), part.c_str()), "Outside preset folder");
			++it;
		}
		Check(!_wcsicmp(path.extension().c_str(), L".jslot"), "Expected .jslot");
		return path;
	}

	// Keep the destination open without write sharing while comparing and
	// publishing. Windows needs delete sharing for atomic replacement.
	class PresetReader
	{
	public:
		explicit PresetReader(const fs::path& path) :
			file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr))
		{}
		~PresetReader()
		{
			if (file != INVALID_HANDLE_VALUE)
				CloseHandle(file);
		}
		PresetReader(const PresetReader&) = delete;
		PresetReader& operator=(const PresetReader&) = delete;

		bool Matches(std::string_view remaining) const
		{
			LARGE_INTEGER size{};
			if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || size.QuadPart != static_cast<int64_t>(remaining.size()))
				return false;
			std::array<char, 16384> buffer;
			while (!remaining.empty()) {
				auto count = std::min(remaining.size(), buffer.size());
				DWORD bytes{};
				if (!ReadFile(file, buffer.data(), DWORD(count), &bytes, nullptr) || bytes != count ||
					!remaining.starts_with(std::string_view(buffer.data(), count)))
					return false;
				remaining.remove_prefix(count);
			}
			return true;
		}

	private:
		HANDLE file;
	};

	// Stage in the destination directory. Never open CharGen's file for writing.
	static void Publish(const fs::path& path, const std::string& original, const std::string& updated)
	{
		auto temp = path;
		temp += std::format(L".cs-{}-{}-{}.tmp", GetCurrentProcessId(), GetCurrentThreadId(), GetTickCount64());
		auto backup = temp;
		backup.replace_extension(L".bak");
		Check(!fs::exists(backup), "Backup already exists");
		HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		Check(file != INVALID_HANDLE_VALUE, "Cannot stage paint preset");
		try {
			DWORD written = 0;
			bool ok = WriteFile(file, updated.data(), DWORD(updated.size()), &written, nullptr) &&
			          written == updated.size() && FlushFileBuffers(file);
			ok = CloseHandle(file) && ok;
			Check(ok, "Incomplete preset write");
			Check(PresetReader(temp).Matches(updated), "Staged preset verification failed");
			const PresetReader destination(path);
			Check(destination.Matches(original), "Preset changed or in use during save");

			// A different editor can still replace the *name*. Retain the exact
			// displaced file until we know it contains the bytes we verified.
			if (!ReplaceFileW(path.c_str(), temp.c_str(), backup.c_str(), 0, nullptr, nullptr)) {
				// Some failure modes move the destination to the backup first.
				// Never replace a new file that has appeared in the meantime.
				if (GetLastError() == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2 &&
					!MoveFileExW(backup.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH))
					throw RecoveryRequired("Replacement failed. Check the preset backup");
				throw std::runtime_error("Cannot replace preset atomically");
			}
			if (!PresetReader(backup).Matches(original))
				throw RecoveryRequired("Concurrent preset replacement. Displaced file retained as .bak");
			DeleteFileW(backup.c_str());
		} catch (...) {
			DeleteFileW(temp.c_str());
			throw;
		}
	}

	// Keep all original JSON numbers byte-for-byte, including high precision sculpt data.
	Materials Transfer(const std::string& raw, const Materials* saving)
	{
		if (saving && saving->empty())
			return {};
		auto path = checkedPath(raw);
		std::ifstream input(path, std::ios::binary | std::ios::ate);
		auto size = input.tellg();
		Check(size > 0 && size <= 64 * 1024 * 1024, "Invalid preset size");
		std::string bytes(static_cast<size_t>(size), '\0');
		input.seekg(0);
		Check(bool(input.read(bytes.data(), size)), "Incomplete preset read");
		input.close();
		auto root = Json::parse(bytes);
		Check(root.is_object() && root.at("version").contains("formatVersion"), "Invalid RaceMenu header");
		if (!saving)
			return Decode(root);
		Check(!root.contains(key), "Unexpected existing paint data");
		auto pos = bytes.find_last_not_of(" \n\r\t");
		Check(pos != bytes.npos && bytes[pos] == '}', "Invalid preset object");
		pos = bytes.find_last_not_of(" \n\r\t", pos - 1) + 1;
		auto updated = bytes;
		updated.insert(pos, ",\n   \"pbrMakeup\" : " + Encode(*saving));
		Check(updated.size() <= 64 * 1024 * 1024, "Extended preset too large");
		Publish(path, bytes, updated);
		return *saving;
	}
}
