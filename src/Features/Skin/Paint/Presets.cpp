#include "Presets.h"

#include <Windows.h>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <random>
#include <vector>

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
		explicit PresetReader(const fs::path& path, DWORD sharing = FILE_SHARE_READ | FILE_SHARE_DELETE, DWORD access = GENERIC_READ) :
			file(CreateFileW(path.c_str(), access, sharing,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr))
		{}
		~PresetReader()
		{
			if (file != INVALID_HANDLE_VALUE)
				CloseHandle(file);
		}
		PresetReader(const PresetReader&) = delete;
		PresetReader& operator=(const PresetReader&) = delete;

		bool Valid() const { return file != INVALID_HANDLE_VALUE; }

		// Hold the name against further writes and renames through the identity
		// check and move. Never move a third writer's file, even for equal bytes.
		bool Withdraw(const BY_HANDLE_FILE_INFORMATION& staged, std::string_view bytes, const fs::path& temp) const
		{
			BY_HANDLE_FILE_INFORMATION current{};
			if (!Valid() || !GetFileInformationByHandle(file, &current) ||
				current.dwVolumeSerialNumber != staged.dwVolumeSerialNumber ||
				current.nFileIndexHigh != staged.nFileIndexHigh || current.nFileIndexLow != staged.nFileIndexLow ||
				!Matches(bytes))
				return false;

			const auto length = DWORD(temp.native().size() * sizeof(wchar_t));
			std::vector<std::byte> buffer(sizeof(FILE_RENAME_INFO) + length);
			auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
			info->ReplaceIfExists = FALSE;
			info->FileNameLength = length;
			std::memcpy(info->FileName, temp.c_str(), length);
			return SetFileInformationByHandle(file, FileRenameInfo, info, DWORD(buffer.size())) != FALSE;
		}

		std::string Read() const
		{
			LARGE_INTEGER size{};
			Check(file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &size) && size.QuadPart >= 0 &&
					  size.QuadPart <= 64 * 1024 * 1024,
				"Invalid or locked preset");
			std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
			DWORD count{};
			Check(ReadFile(file, bytes.data(), DWORD(bytes.size()), &count, nullptr) && count == bytes.size(), "Incomplete preset read");
			return bytes;
		}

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
	static void Publish(const fs::path& path, const std::optional<std::string>& original, const std::string& updated)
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
			BY_HANDLE_FILE_INFORMATION staged{};
			bool ok = WriteFile(file, updated.data(), DWORD(updated.size()), &written, nullptr) &&
			          written == updated.size() && FlushFileBuffers(file) && GetFileInformationByHandle(file, &staged);
			ok = CloseHandle(file) && ok;
			Check(ok, "Incomplete preset write");
			Check(PresetReader(temp).Matches(updated), "Staged preset verification failed");
			if (!original) {
				// A competing creator owns the name if it appeared while CharGen was saving.
				Check(MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH), "Cannot publish new preset");
				return;
			}
			const PresetReader destination(path);
			Check(destination.Matches(*original), "Preset changed or in use during save");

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
			if (!PresetReader(backup).Matches(*original)) {
				// A competing rename won after the comparison. Withdraw only our
				// own revision and restore the displaced one without overwriting
				// any file created in the meantime.
				if (PresetReader(path, FILE_SHARE_READ, GENERIC_READ | DELETE).Withdraw(staged, updated, temp)) {
					if (MoveFileExW(backup.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH))
						throw RecoveryRequired("Concurrent preset restored. Paint save retained as .tmp", true);
					MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH);
				}
				throw RecoveryRequired("Concurrent preset replacement. Check the recovery files");
			}
			DeleteFileW(backup.c_str());
		} catch (const RecoveryRequired&) {
			// If both replacement and rollback failed, the .tmp is the only complete new save.
			throw;
		} catch (...) {
			DeleteFileW(temp.c_str());
			throw;
		}
	}

	struct Transaction::State
	{
		fs::path destination;
		std::string native;
		std::unique_ptr<PresetReader> readLock;
		std::optional<std::string> original;
		Materials values;
		fs::path staging;
		HANDLE reservation = INVALID_HANDLE_VALUE;

		~State()
		{
			if (reservation != INVALID_HANDLE_VALUE) {
				CloseHandle(reservation);
				DeleteFileW(staging.c_str());
			}
		}
	};

	Transaction::Transaction(const std::string& raw, const Materials* saving) :
		state(std::make_unique<State>())
	{
		auto& op = *state;
		op.destination = checkedPath(raw);
		op.native = raw;
		if (!saving) {
			// Pin the same file through both native load and paint decoding.
			op.readLock = std::make_unique<PresetReader>(op.destination, FILE_SHARE_READ);
			Check(op.readLock->Valid(), "Preset unavailable for shared read");
			return;
		}
		op.values = *saving;
		if (op.values.empty())
			return;  // CharGen is the sole writer.
		fs::create_directories(op.destination.parent_path());
		if (fs::exists(op.destination))
			op.original = PresetReader(op.destination).Read();

		// Give CharGen a private sibling, never infer its output by reopening the public name.
		auto suffix = std::format(".cs-{:08x}{:08x}.jslot", std::random_device{}(), std::random_device{}());
		op.native = raw.substr(0, raw.size() - 6) + suffix;
		op.staging = checkedPath(op.native);
		op.reservation = CreateFileW(op.staging.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		Check(op.reservation != INVALID_HANDLE_VALUE, "Cannot reserve preset staging file");
	}

	Transaction::~Transaction() = default;

	const std::string& Transaction::nativePath() const
	{
		return state->native;
	}

	Materials Transaction::finish()
	{
		Check(bool(state), "Preset transaction already finished");
		auto op = std::move(state);
		if (!op->readLock && op->values.empty())
			return {};
		auto bytes = op->readLock ? op->readLock->Read() : PresetReader(op->staging, FILE_SHARE_READ).Read();
		auto root = Json::parse(bytes);
		Check(root.is_object() && root.at("version").contains("formatVersion"), "Invalid RaceMenu header");
		if (op->readLock)
			return Decode(root);
		// Keep sculpt precision and formatting byte-for-byte.
		Check(!root.contains(key), "Unexpected existing paint data");
		auto pos = bytes.find_last_not_of(" \n\r\t");
		Check(pos != bytes.npos && bytes[pos] == '}', "Invalid preset object");
		pos = bytes.find_last_not_of(" \n\r\t", pos - 1) + 1;
		bytes.insert(pos, ",\n   \"pbrMakeup\" : " + Encode(op->values));
		Check(bytes.size() <= 64 * 1024 * 1024, "Extended preset too large");
		Publish(op->destination, op->original, bytes);
		return std::move(op->values);
	}
}
