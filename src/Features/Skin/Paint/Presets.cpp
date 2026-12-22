#include "Presets.h"

#include <Windows.h>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <ktmw32.h>
#include <random>
#include <type_traits>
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

	// Keep both non-replacing moves private until commit where the volume
	// supports it. Neither KTM nor the transacted file API is a DLL import.
	class Publication
	{
	public:
		explicit Publication(bool existing)
		{
			if (!existing)
				return;
			module.reset(LoadLibraryExW(L"KtmW32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
			if (!module) {
				Check(GetLastError() == ERROR_MOD_NOT_FOUND, "Cannot load transaction support");
				return;
			}
			auto create = reinterpret_cast<decltype(&CreateTransaction)>(GetProcAddress(module.get(), "CreateTransaction"));
			commit = reinterpret_cast<decltype(&CommitTransaction)>(GetProcAddress(module.get(), "CommitTransaction"));
			open = reinterpret_cast<decltype(&CreateFileTransactedW)>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateFileTransactedW"));
			if (create && commit && open) {
				transaction = create(nullptr, nullptr, 0, 0, 0, 0, nullptr);
				Check(Active() || Unsupported(GetLastError()), "Cannot start preset transaction");
			}
		}
		~Publication()
		{
			// Closing the last handle rolls back an uncommitted transaction.
			if (Active())
				CloseHandle(transaction);
		}
		Publication(const Publication&) = delete;
		Publication& operator=(const Publication&) = delete;

		bool Active() const { return transaction != INVALID_HANDLE_VALUE; }

		HANDLE Open(const fs::path& path, DWORD access, DWORD creation)
		{
			if (Active()) {
				HANDLE file = open(path.c_str(), access, FILE_SHARE_READ, nullptr, creation, FILE_ATTRIBUTE_NORMAL, nullptr, transaction, nullptr, nullptr);
				if (file != INVALID_HANDLE_VALUE || creation != CREATE_NEW)
					return file;
				// Only the first, private create can select the portable path.
				// A sharing violation, conflict or failed commit must not retry.
				if (!Unsupported(GetLastError()))
					return INVALID_HANDLE_VALUE;
				CloseHandle(transaction);
				transaction = INVALID_HANDLE_VALUE;
			}
			return CreateFileW(path.c_str(), access, FILE_SHARE_READ, nullptr, creation, FILE_ATTRIBUTE_NORMAL, nullptr);
		}

		void Commit() const
		{
			if (Active())
				Check(commit(transaction) != FALSE, "Cannot commit preset");
		}

	private:
		static bool Unsupported(DWORD error)
		{
			return error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION || error == ERROR_CALL_NOT_IMPLEMENTED ||
			       error == ERROR_TRANSACTIONS_UNSUPPORTED_REMOTE || error == ERROR_RM_NOT_ACTIVE;
		}
		std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> module{ nullptr, FreeLibrary };
		HANDLE transaction = INVALID_HANDLE_VALUE;
		decltype(&CommitTransaction) commit{};
		decltype(&CreateFileTransactedW) open{};
	};

	// Prepare both names before moving the original. A rename must never
	// replace a file another writer created while the name was vacant.
	struct RenameTarget
	{
		std::vector<std::byte> buffer;
		explicit RenameTarget(const fs::path& path) :
			buffer(sizeof(FILE_RENAME_INFO) + path.native().size() * sizeof(wchar_t))
		{
			auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
			info->ReplaceIfExists = FALSE;
			info->FileNameLength = DWORD(path.native().size() * sizeof(wchar_t));
			std::memcpy(info->FileName, path.c_str(), info->FileNameLength);
		}
	};

	struct FileIdentity
	{
		DWORD volume, high, low;
		bool operator==(const FileIdentity&) const = default;
	};

	struct Original
	{
		FileIdentity identity;
		std::string bytes;
	};

	class PresetFile
	{
	public:
		explicit PresetFile(const fs::path& path) :
			file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr))
		{}
		PresetFile(Publication& op, const fs::path& path, DWORD access, DWORD creation) :
			file(op.Open(path, access, creation))
		{}
		~PresetFile()
		{
			if (file != INVALID_HANDLE_VALUE)
				CloseHandle(file);
		}
		PresetFile(const PresetFile&) = delete;
		PresetFile& operator=(const PresetFile&) = delete;

		bool Valid() const { return file != INVALID_HANDLE_VALUE; }

		FileIdentity Identity() const
		{
			BY_HANDLE_FILE_INFORMATION info{};
			Check(Valid() && GetFileInformationByHandle(file, &info), "Cannot identify preset");
			return { info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow };
		}

		// A virtual filesystem can redirect CreateFile without redirecting
		// FileRenameInfo. Keep the existing virtual mapping's backing name.
		fs::path OpenedPath() const
		{
			const auto size = GetFinalPathNameByHandleW(file, nullptr, 0, FILE_NAME_OPENED);
			Check(size != 0, "Cannot resolve preset");
			std::wstring buffer(size, L'\0');
			const auto length = GetFinalPathNameByHandleW(file, buffer.data(), size, FILE_NAME_OPENED);
			Check(length && length < size, "Cannot resolve preset");
			buffer.resize(length);
			return fs::path(std::move(buffer));
		}

		bool MoveTo(RenameTarget& target) const
		{
			return SetFileInformationByHandle(file, FileRenameInfo, target.buffer.data(), DWORD(target.buffer.size())) != FALSE;
		}

		bool Discard() const
		{
			FILE_DISPOSITION_INFO disposition{ TRUE };
			return SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) != FALSE;
		}

		void Stage(std::string_view bytes) const
		{
			DWORD written{};
			Check(WriteFile(file, bytes.data(), DWORD(bytes.size()), &written, nullptr) &&
					  written == bytes.size() && FlushFileBuffers(file),
				"Incomplete preset write");
			Check(SetFilePointerEx(file, {}, nullptr, FILE_BEGIN) && Matches(bytes), "Staged preset verification failed");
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
	static void StagePublication(Publication& op, const fs::path& path, const std::optional<Original>& original, const std::string& updated)
	{
		auto temp = path;
		temp += std::format(L".cs-{}-{}-{}.tmp", GetCurrentProcessId(), GetCurrentThreadId(), GetTickCount64());
		auto backup = temp;
		backup.replace_extension(L".bak");
		PresetFile staged(op, temp, GENERIC_READ | GENERIC_WRITE | DELETE, CREATE_NEW);
		Check(staged.Valid(), "Cannot stage paint preset");
		try {
			staged.Stage(updated);
			if (!original) {
				RenameTarget publish(path);
				Check(staged.MoveTo(publish), "Cannot publish new preset");
				return;
			}

			// Pin both files against writes and renames. Park exactly the file
			// we compared, then publish only if the name is still vacant.
			PresetFile destination(op, path, GENERIC_READ | DELETE, OPEN_EXISTING);
			Check(destination.Identity() == original->identity && destination.Matches(original->bytes), "Preset changed or in use during save");
			Check(staged.Identity().volume == original->identity.volume, "Preset staging and destination are on different volumes");
			const auto actual = destination.OpenedPath();
			Check(!_wcsicmp(actual.filename().c_str(), path.filename().c_str()), "Unexpected preset redirection");
			RenameTarget publish(actual);
			RenameTarget park(actual.parent_path() / backup.filename());
			Check(destination.MoveTo(park), "Cannot back up preset");
			if (!staged.MoveTo(publish)) {
				if (op.Active())
					throw std::runtime_error("Cannot publish transacted preset");
				if (destination.MoveTo(publish))
					throw RecoveryRequired("Original restored. Paint save retained as .tmp", true);
				throw RecoveryRequired("Preset publication blocked. Check the recovery files");
			}
			// Only a transactional publication can still be aborted at this point.
			if (!destination.Discard() && op.Active())
				throw std::runtime_error("Cannot retire previous preset");
		} catch (const RecoveryRequired&) {
			// Leave the complete new save beside the destination for recovery.
			throw;
		} catch (...) {
			if (!op.Active())
				staged.Discard();
			throw;
		}
	}

	struct Transaction::State
	{
		fs::path destination;
		std::string native;
		std::unique_ptr<PresetFile> readLock;
		std::optional<Original> original;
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
			op.readLock = std::make_unique<PresetFile>(op.destination);
			Check(op.readLock->Valid(), "Preset unavailable for shared read");
			return;
		}
		op.values = *saving;
		if (op.values.empty())
			return;  // CharGen is the sole writer.
		fs::create_directories(op.destination.parent_path());
		if (fs::exists(op.destination)) {
			PresetFile current(op.destination);
			op.original = Original{ current.Identity(), current.Read() };
		}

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
		auto bytes = op->readLock ? op->readLock->Read() : PresetFile(op->staging).Read();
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
		Publication publication(op->original.has_value());
		StagePublication(publication, op->destination, op->original, bytes);
		publication.Commit();
		return std::move(op->values);
	}
}
