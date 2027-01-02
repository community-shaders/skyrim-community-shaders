// logs/ and shader-variants/. DXVK, whose logs and fault dump are among them, draws what other plugins ask of D3D11.

#include "SectionsInternal.h"

#include "Utils/CompiledShaders.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"

#include <algorithm>
#include <fstream>

namespace Diagnostics::Sections
{
	namespace
	{
		constexpr std::uintmax_t kLogHead = 1ull << 20;  // the session's setup lines
		constexpr std::uintmax_t kLogTail = 32ull << 20;

		/** @brief In 100 ns since 1601, as Windows' file times. */
		std::int64_t SessionStart()
		{
			FILETIME created{}, exited{}, kernel{}, user{};
			GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
			return static_cast<std::int64_t>(static_cast<std::uint64_t>(created.dwHighDateTime) << 32 | created.dwLowDateTime);
		}

		class Logs final : public Capture::Contributor
		{
		public:
			void Write(Capture::Writer& a_writer) override
			{
				WriteVariantLists(a_writer);
				if (const auto folder = logger::log_directory())
					(void)WriteLogs(a_writer, *folder);
			}
		};
	}

	std::optional<std::string> ReadClipped(const std::filesystem::path& a_path)
	{
		std::error_code error;
		const auto size = std::filesystem::file_size(a_path, error);
		std::ifstream in(a_path, std::ios::binary);
		if (error || !in)
			return std::nullopt;
		const auto read = [&](std::uintmax_t a_from, std::uintmax_t a_count) -> std::optional<std::string> {
			std::string text(static_cast<std::size_t>(a_count), '\0');
			in.seekg(static_cast<std::streamoff>(a_from));
			in.read(text.data(), static_cast<std::streamsize>(a_count));
			if (!in)
				return std::nullopt;
			return text;
		};
		if (size <= kLogHead + kLogTail)
			return read(0, size);
		const auto head = read(0, kLogHead), tail = read(size - kLogTail, kLogTail);
		if (!head || !tail)
			return std::nullopt;
		return *head + fmt::format("\n\n[... {} bytes left out by the capture ...]\n\n", size - kLogHead - kLogTail) + *tail;
	}

	bool IsLogFile(std::string_view a_name)
	{
		return a_name == "communityshaders.log" || a_name.ends_with("_d3d11.log") || a_name.ends_with("_dxgi.log") || a_name == "communityshaders-dclf.ini" ||
		       a_name == "communityshaders.env";
	}

	bool WriteLogs(Capture::Writer& a_writer, const std::filesystem::path& a_folder)
	{
		bool whole = true;
		std::error_code error;
		std::filesystem::directory_iterator at(a_folder, error);
		// A folder that is not there holds no logs.
		if (error == std::errc::no_such_file_or_directory)
			return true;
		std::error_code listing = error;
		for (; !listing && at != std::filesystem::directory_iterator(); at.increment(listing)) {
			const auto& entry = *at;
			const auto file = Util::PathHelpers::ToUtf8(entry.path().filename());
			const auto name = Util::ToLower(file);
			const bool fault = name.ends_with("_device_fault.bin");
			const bool report = fault || (name.starts_with("communityshaders-hang-") && name.ends_with(".txt"));
			// The reports of earlier sessions stay in the folder.
			if (report ? entry.last_write_time(error).time_since_epoch().count() < SessionStart() : !IsLogFile(name))
				continue;
			const auto target = "logs/" + file;
			if (fault) {
				std::filesystem::create_directories(a_writer.Folder() / "logs", error);
				std::filesystem::copy_file(entry.path(), a_writer.Folder() / "logs" / entry.path().filename(), std::filesystem::copy_options::overwrite_existing, error);
				a_writer.Note(target, error ? "failed: " + error.message() : "ok");
				whole &= !error;
			} else if (auto text = ReadClipped(entry.path()))
				whole &= a_writer.Text(target, std::move(*text));
			else {
				a_writer.Note(target, "failed: could not read it");
				whole = false;
			}
		}
		if (listing) {
			a_writer.Note("logs/", "failed: not every log was found: " + listing.message());
			whole = false;
		}
		return whole;
	}

	void WriteVariantLists(Capture::Writer& a_writer)
	{
		for (const auto& path : Util::CompiledShaders::VariantLists()) {
			const auto target = "shader-variants/" + Util::PathHelpers::ToUtf8(path.filename());
			if (auto text = ReadClipped(path))
				a_writer.Text(target, std::move(*text));
			else
				a_writer.Note(target, "failed: could not read it");
		}
	}

	void RegisterLogs() { Capture::Register({ .name = "logs/", .stage = Capture::Stage::Finish, .order = 100 }, std::make_unique<Logs>()); }
}
