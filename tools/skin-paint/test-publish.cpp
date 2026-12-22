#include "../../src/Features/Skin/Paint/Presets.h"
#include <Windows.h>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <ktmw32.h>
#include <thread>

// Run a competing editor at the precise boundary between validation and
// publication. All renames, locks and file writes use the real Windows APIs.
static std::function<bool()> beforeRename;
static bool portable = false;
static bool failCommit = false;
static BOOL WINAPI RejectCommit(HANDLE)
{
	SetLastError(ERROR_TRANSACTIONAL_CONFLICT);
	return FALSE;
}
static FARPROC WINAPI ResolveApi(HMODULE module, LPCSTR name)
{
	if (portable && std::string_view(name) == "CreateTransaction")
		return nullptr;
	if (failCommit && std::string_view(name) == "CommitTransaction")
		return reinterpret_cast<FARPROC>(&RejectCommit);
	return GetProcAddress(module, name);
}
static BOOL WINAPI RenameWithRace(HANDLE file, FILE_INFO_BY_HANDLE_CLASS kind, LPVOID info, DWORD size)
{
	if (kind == FileRenameInfo && beforeRename && !beforeRename()) {
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	return SetFileInformationByHandle(file, kind, info, size);
}
#define SetFileInformationByHandle RenameWithRace
#define GetProcAddress ResolveApi
#include "../../src/Features/Skin/Paint/Presets.cpp"
#undef GetProcAddress
#undef SetFileInformationByHandle

int main()
{
	using namespace SkinPaint;
	namespace fs = std::filesystem;
	// Exercise the real Windows replacement path in an isolated, disposable game root.
	const auto before = fs::current_path();
	const auto root = fs::temp_directory_path() / std::format("cs-paint-{}-{}", GetCurrentProcessId(), GetTickCount64());
	if (!fs::create_directory(root))
		return 1;
	fs::current_path(root);
	const fs::path path = "Data/SKSE/Plugins/CharGen/Presets/paint.jslot";
	fs::create_directories(path.parent_path());
	const std::string original = R"({"version":{"formatVersion":1},"sculpt":[0.12345678901234567890]})";
	std::ofstream(path, std::ios::binary) << original;
	const Materials values{ { { Part::Body, 0 }, { 24, 100 } } };
	auto read = [&] {
		std::ifstream in(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(in), {});
	};
	const auto save = [&] {
		Presets::Transaction op(path.string(), &values);
		assert(op.nativePath() != path.string());
		std::ofstream(op.nativePath(), std::ios::binary) << original;
		return op.finish();
	};
	const auto checkLocked = [&](DWORD access, DWORD share) {
		HANDLE lock = CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING, 0, nullptr);
		assert(lock != INVALID_HANDLE_VALUE);
		bool failed = false;
		try {
			save();
		} catch (const std::exception&) {
			failed = true;
		}
		CloseHandle(lock);
		assert(failed && read() == original);
		assert(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator{}) == 1);
	};
	checkLocked(GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE);
	checkLocked(GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
	assert(Presets::Transaction(path.string()).finish().empty());
	save();
	assert(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator{}) == 1);
	assert(read().starts_with(original.substr(0, original.size() - 1)));
	assert(Presets::Transaction(path.string()).finish() == values);
	{
		Presets::Transaction load(path.string());
		auto writer = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, 0, nullptr);
		assert(writer == INVALID_HANDLE_VALUE);
		assert(!MoveFileExW(path.c_str(), L"moved.jslot", 0));
		assert(load.finish() == values);
	}

	const std::string newer = R"({"version":{"formatVersion":2},"sculpt":[999]})";
	auto conflict = [&](bool existing) {
		if (!existing)
			fs::remove(path);
		Presets::Transaction op(path.string(), &values);
		std::ofstream(op.nativePath()) << original;
		std::ofstream(path) << newer;
		bool rejected = false;
		try {
			op.finish();
		} catch (const std::exception&) {
			rejected = true;
		}
		assert(rejected && read() == newer);
	};
	conflict(true);
	conflict(false);
	// A different file with identical contents still belongs to the other writer.
	{
		Presets::Transaction op(path.string(), &values);
		std::ofstream(op.nativePath()) << original;
		const auto other = path.parent_path() / "same.tmp";
		std::ofstream(other) << newer;
		assert(MoveFileExW(other.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
		bool rejected = false;
		try {
			op.finish();
		} catch (const std::runtime_error&) {
			rejected = true;
		}
		assert(rejected && read() == newer);
	}
	// Even a rename after the byte comparison cannot displace the pinned file.
	unsigned step = 0;
	beforeRename = [&] {
		if (++step == 1) {
			const auto other = path.parent_path() / "competing.tmp";
			std::ofstream(other, std::ios::binary) << newer;
			assert(!MoveFileExW(other.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
			fs::remove(other);
		}
		return true;
	};
	assert(save() == values && step == 2);
	beforeRename = {};
	assert(Presets::Transaction(path.string()).finish() == values);

	// Observe the public name from an unrelated thread after the first move.
	// On a transaction-capable volume even a failed second move stays private.
	HANDLE probe = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	DWORD flags{};
	assert(GetVolumeInformationByHandleW(probe, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0));
	CloseHandle(probe);
	if (flags & FILE_SUPPORTS_TRANSACTIONS) {
		for (bool fail : { false, true }) {
			std::ofstream(path, std::ios::binary) << original;
			step = 0;
			beforeRename = [&] {
				if (++step == 1)
					return true;
				assert(step == 2);
				std::thread reader([&] {
					assert(read() == original);
					const auto other = path.parent_path() / "other.tmp";
					std::ofstream(other) << newer;
					assert(!MoveFileExW(other.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
					fs::remove(other);
				});
				reader.join();
				return !fail;
			};
			bool rejected = false;
			try {
				assert(save() == values);
			} catch (const std::runtime_error&) {
				rejected = true;
			}
			beforeRename = {};
			assert(step == 2 && rejected == fail);
			if (fail)
				assert(read() == original);
			else
				assert(Presets::Transaction(path.string()).finish() == values);
			assert(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator{}) == 1);
		}
		failCommit = true;
		bool rejected = false;
		try {
			save();
		} catch (const std::runtime_error& ex) {
			rejected = std::string_view(ex.what()) == "Cannot commit preset";
		}
		failCommit = false;
		assert(rejected && read() == original);
		assert(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator{}) == 1);
	}

	// Exercise the non-transactional recovery path even on NTFS.
	portable = true;
	enum class Race
	{
		Creator,
		Locked,
		FailedPublish,
		DuringRestore
	};
	for (auto race : { Race::Creator, Race::Locked, Race::FailedPublish, Race::DuringRestore }) {
		std::ofstream(path, std::ios::binary) << original;
		HANDLE lock = INVALID_HANDLE_VALUE;
		step = 0;
		beforeRename = [&] {
			switch (++step) {
			case 1:  // Park the verified original.
				return true;
			case 2:  // Publish. No tentative version may be visible here.
				assert(!fs::exists(path));
				if (race == Race::FailedPublish || race == Race::DuringRestore)
					return false;
				std::ofstream(path, std::ios::binary) << newer;
				if (race == Race::Locked) {
					lock = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
					assert(lock != INVALID_HANDLE_VALUE);
				}
				return true;
			default:  // Rollback must respect both earlier and later creators.
				assert(step == 3);
				if (race == Race::Creator || race == Race::Locked)
					assert(read() == newer);
				else
					assert(!fs::exists(path));
				if (race == Race::DuringRestore)
					std::ofstream(path, std::ios::binary) << newer;
				return true;
			}
		};
		bool notified = false;
		try {
			save();
		} catch (const Presets::RecoveryRequired& ex) {
			notified = true;
			assert(ex.restoredOriginal == (race == Race::FailedPublish));
		}
		beforeRename = {};
		if (lock != INVALID_HANDLE_VALUE)
			CloseHandle(lock);
		assert(notified && step == 3);
		assert(read() == (race == Race::FailedPublish ? original : newer));
		unsigned recovered = 0;
		for (const auto& file : fs::directory_iterator(path.parent_path())) {
			if (file.path() == path)
				continue;
			std::ifstream input(file.path(), std::ios::binary);
			const std::string data(std::istreambuf_iterator<char>(input), {});
			if (file.path().extension() == ".bak")
				assert(race != Race::FailedPublish && data == original);
			else {
				assert(file.path().extension() == ".tmp");
				assert(Presets::Decode(Presets::Json::parse(data)) == values);
			}
			input.close();
			fs::remove(file.path());
			++recovered;
		}
		assert(recovered == (race == Race::FailedPublish ? 1u : 2u));
	}
	portable = false;
	fs::remove(path);
	{
		Presets::Transaction canceled(path.string(), &values);
		std::ofstream(canceled.nativePath()) << "incomplete";
	}
	assert(fs::is_empty(path.parent_path()));
	assert(save() == values);
	const auto added = fs::file_size(path) - original.size();
	for (const auto excess : { 0u, 1u }) {
		Presets::Transaction op(path.string(), &values);
		auto content = original;
		content.resize(64 * 1024 * 1024 - added + excess, ' ');
		std::ofstream(op.nativePath(), std::ios::binary) << content;
		const auto old = read();
		try {
			op.finish();
			assert(!excess && fs::file_size(path) == 64 * 1024 * 1024);
			assert(Presets::Transaction(path.string()).finish() == values);
		} catch (const std::exception& ex) {
			assert(excess && std::string_view(ex.what()) == "Extended preset too large" && read() == old);
		}
	}
	assert(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator{}) == 1);
	fs::current_path(before);
	fs::remove_all(root);
	std::cout << "Passed read locks, competing writers, cleanup, precision, size limits and round trip\n";
	return 0;
}
