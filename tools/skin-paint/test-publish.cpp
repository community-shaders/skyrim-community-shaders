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
	const auto checkLocked = [&](DWORD access, DWORD share) {
		HANDLE lock = CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING, 0, nullptr);
		assert(lock != INVALID_HANDLE_VALUE);
		bool failed = false;
		try {
			Presets::Transfer(path.string(), &values);
		} catch (const std::exception&) {
			failed = true;
		}
		CloseHandle(lock);
		assert(failed && read() == original);
		assert(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator{}) == 1);
	};
	checkLocked(GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE);
	checkLocked(GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
	assert(Presets::Transfer(path.string(), nullptr).empty());
	Presets::Transfer(path.string(), &values);
	assert(std::distance(fs::directory_iterator(path.parent_path()), fs::directory_iterator{}) == 1);
	assert(read().starts_with(original.substr(0, original.size() - 1)));
	assert(Presets::Transfer(path.string(), nullptr) == values);
	fs::current_path(before);
	fs::remove_all(root);
	std::cout << "Passed locked destination, cleanup, sculpt preservation and round trip\n";
}
