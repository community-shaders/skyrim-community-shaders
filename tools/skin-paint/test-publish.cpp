#include "../../src/Features/Skin/Paint/Presets.h"
#include <Windows.h>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>

// Run a competing editor at the precise boundary between validation and
// publication. All renames, locks and file writes use the real Windows APIs.
static std::function<void(LPCWSTR)> beforeReplace, afterReplace, beforeRestore;
static BOOL WINAPI ReplaceWithRace(LPCWSTR path, LPCWSTR staged, LPCWSTR backup, DWORD flags, LPVOID exclude, LPVOID reserved)
{
	if (beforeReplace)
		beforeReplace(path);
	const auto result = ReplaceFileW(path, staged, backup, flags, exclude, reserved);
	if (result && afterReplace)
		afterReplace(path);
	return result;
}
static BOOL WINAPI MoveWithRace(LPCWSTR from, LPCWSTR to, DWORD flags)
{
	if (beforeRestore && std::filesystem::path(from).extension() == ".bak")
		beforeRestore(to);
	return MoveFileExW(from, to, flags);
}
#define ReplaceFileW ReplaceWithRace
#define MoveFileExW MoveWithRace
#include "../../src/Features/Skin/Paint/Presets.cpp"
#undef MoveFileExW
#undef ReplaceFileW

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
	const auto replace = [&](LPCWSTR dest, const std::string& content) {
		const auto other = path.parent_path() / "competing.tmp";
		std::ofstream(other, std::ios::binary) << content;
		assert(ReplaceFileW(dest, other.c_str(), nullptr, 0, nullptr, nullptr));
	};
	enum class Race
	{
		Rename,
		ThirdWriter,
		Locked,
		DuringRestore
	};
	for (auto race : { Race::Rename, Race::ThirdWriter, Race::Locked, Race::DuringRestore }) {
		std::ofstream(path, std::ios::binary) << original;
		beforeReplace = [&](LPCWSTR dest) { replace(dest, newer); };
		const std::string latest = R"({"version":{"formatVersion":3},"sculpt":[888]})";
		HANDLE lock = INVALID_HANDLE_VALUE;
		if (race == Race::ThirdWriter)
			afterReplace = [&](LPCWSTR dest) { replace(dest, latest); };
		if (race == Race::Locked)
			afterReplace = [&](LPCWSTR dest) {
				lock = CreateFileW(dest, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
				assert(lock != INVALID_HANDLE_VALUE);
			};
		if (race == Race::DuringRestore)
			beforeRestore = [&](LPCWSTR dest) {
				assert(!fs::exists(dest));
				std::ofstream(fs::path(dest), std::ios::binary) << latest;
			};
		bool notified = false;
		try {
			save();
		} catch (const Presets::RecoveryRequired& ex) {
			notified = true;
			assert(ex.restoredOriginal == (race == Race::Rename));
		}
		beforeReplace = afterReplace = beforeRestore = {};
		if (lock != INVALID_HANDLE_VALUE)
			CloseHandle(lock);
		assert(notified);
		if (race == Race::Locked)
			assert(Presets::Transaction(path.string()).finish() == values);
		else
			assert(read() == (race == Race::Rename ? newer : latest));
		unsigned recovered = 0;
		for (const auto& file : fs::directory_iterator(path.parent_path())) {
			if (file.path() == path)
				continue;
			std::ifstream input(file.path(), std::ios::binary);
			const std::string data(std::istreambuf_iterator<char>(input), {});
			if (file.path().extension() == ".bak")
				assert(race != Race::Rename && data == newer);
			else {
				assert(file.path().extension() == ".tmp" && (race == Race::Rename || race == Race::DuringRestore));
				assert(Presets::Decode(Presets::Json::parse(data)) == values);
			}
			input.close();
			fs::remove(file.path());
			++recovered;
		}
		assert(recovered == (race == Race::DuringRestore ? 2u : 1u));
	}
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
}
