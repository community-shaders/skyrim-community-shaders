// logs/: CommunityShaders.log, DXVK's logs and its device fault dump, the switch files and the watchdog's hang reports.

#include "SectionsInternal.h"

#include <algorithm>
#include <fstream>
#include <optional>

namespace Diagnostics::Sections
{
	namespace
	{
		constexpr std::uintmax_t kLogHead = 1ull << 20;   // the start of a long log, the session's setup lines
		constexpr std::uintmax_t kLogTail = 32ull << 20;  // and its end, the lines leading up to the capture

		/** @brief The file's text, only its head and tail when it is longer than both. Nothing when it cannot be read. */
		std::optional<std::string> ReadClipped(const std::filesystem::path& a_path)
		{
			std::error_code error;
			const auto size = std::filesystem::file_size(a_path, error);
			std::ifstream in(a_path, std::ios::binary);
			if (error || !in)
				return std::nullopt;
			const auto read = [&](std::uintmax_t a_from, std::uintmax_t a_count) {
				std::string text(static_cast<std::size_t>(a_count), '\0');
				in.seekg(static_cast<std::streamoff>(a_from));
				in.read(text.data(), static_cast<std::streamsize>(a_count));
				text.resize(static_cast<std::size_t>(in.gcount()));
				in.clear();
				return text;
			};
			if (size <= kLogHead + kLogTail)
				return read(0, size);
			return read(0, kLogHead) + fmt::format("\n\n[... {} bytes left out by the capture ...]\n\n", size - kLogHead - kLogTail) + read(size - kLogTail, kLogTail);
		}

		class Logs final : public Capture::Contributor
		{
		public:
			void Write(Capture::Writer& a_writer) override
			{
				const auto folder = logger::log_directory();
				if (!folder)
					return;
				std::error_code error;
				for (const auto& entry : std::filesystem::directory_iterator(*folder, error)) {
					if (!entry.is_regular_file())
						continue;
					const auto file = entry.path().filename().string();
					auto name = file;
					std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					const auto target = "logs/" + file;
					if (name.ends_with("_device_fault.bin")) {
						std::filesystem::create_directories(a_writer.Folder() / "logs", error);
						std::filesystem::copy_file(entry.path(), a_writer.Folder() / target, std::filesystem::copy_options::overwrite_existing, error);
						a_writer.Note(target, error ? "failed: " + error.message() : "ok");
						continue;
					}
					const bool log = name == "communityshaders.log" || name.ends_with("_d3d11.log") || name.ends_with("_dxgi.log") ||
					                 name == "communityshaders-dclf.ini" || name == "communityshaders.env";
					// The watchdog's hang reports have every thread's stack from when the render thread stopped presenting.
					const bool hangReport = name.starts_with("communityshaders-hang-") && name.ends_with(".txt");
					if (!log && !hangReport)
						continue;
					if (auto text = ReadClipped(entry.path()))
						a_writer.Text(target, std::move(*text));
					else
						a_writer.Note(target, "failed: could not read it");
				}
			}
		};
	}

	void RegisterLogs() { Capture::Register({ .name = "logs/", .stage = Capture::Stage::Finish, .order = 100 }, std::make_unique<Logs>()); }
}
