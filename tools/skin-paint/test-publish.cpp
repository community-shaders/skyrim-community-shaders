#include "../../src/Features/Skin/Paint/Presets.h"
#include <Windows.h>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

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
