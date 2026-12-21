#include "Presets.h"

#include <Windows.h>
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

	// Stage in the destination directory. A locked file or unsupported virtual
	// filesystem must fail without opening the CharGen preset for writing.
	static void Publish(const fs::path& path, const std::string& original, const std::string& updated)
	{
		auto temp = path;
		temp += std::format(L".cs-{}-{}-{}.tmp", GetCurrentProcessId(), GetCurrentThreadId(), GetTickCount64());
		HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		Check(file != INVALID_HANDLE_VALUE, "Cannot stage paint preset");
		try {
			DWORD written = 0;
			bool ok = WriteFile(file, updated.data(), DWORD(updated.size()), &written, nullptr) &&
			          written == updated.size() && FlushFileBuffers(file);
			ok = CloseHandle(file) && ok;
			Check(ok, "Incomplete preset write");
			const auto matches = [](const fs::path& name, const std::string& expected) {
				std::ifstream stream(name, std::ios::binary);
				std::array<char, 16384> buffer;
				std::string_view remaining = expected;
				while (!remaining.empty()) {
					auto count = std::min(remaining.size(), buffer.size());
					if (!stream.read(buffer.data(), count) || !remaining.starts_with(std::string_view(buffer.data(), count)))
						return false;
					remaining.remove_prefix(count);
				}
				return stream.peek() == EOF && !stream.bad();
			};
			Check(matches(temp, updated), "Staged preset verification failed");
			Check(matches(path, original), "Preset changed during save");
			Check(MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH | MOVEFILE_REPLACE_EXISTING),
				"Cannot replace preset atomically");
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
