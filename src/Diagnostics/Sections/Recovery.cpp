#include "Recovery.h"

#include "SectionsInternal.h"

#include "Diagnostics/Capture/Capture.h"
#include "RenderGraph/Async/Lanes.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace Diagnostics::Sections::Recovery
{
	namespace
	{
		namespace fs = std::filesystem;

		constexpr std::string_view kNote = "CommunityShaders.session", kRecord = "CommunityShaders-LastSession.json", kLast = "-Last.log";
		constexpr std::uint64_t kLargestDump = 256ull << 20;
		// 100 ns: a file system's times may be this much coarser than the clock.
		constexpr std::uint64_t kSlack = 2ull * 10'000'000;

		struct Evidence
		{
			fs::path path;
			End kind = End::Unknown;
		};

		struct Found
		{
			End end = End::Unknown;
			std::uint64_t started = 0, ended = 0;  // FILETIME. The next start's, when the end itself is not known
			std::vector<Evidence> files;
			std::vector<fs::path> logs, cutOff;
		};

		// Written by AtLoad, before any other thread of ours. The render thread's from then on.
		std::optional<Found> found;
		std::vector<fs::path> finished;  // folders of captures whose zip is whole
		fs::path root;
		fs::path note;  // this session's. Empty: another game runs from the same folder, and the files are its own

		std::uint64_t Ticks(const FILETIME& a_time) { return static_cast<std::uint64_t>(a_time.dwHighDateTime) << 32 | a_time.dwLowDateTime; }

		std::uint64_t Now()
		{
			FILETIME now{};
			GetSystemTimeAsFileTime(&now);
			return Ticks(now);
		}

		std::uint64_t Written(const fs::path& a_path)
		{
			WIN32_FILE_ATTRIBUTE_DATA data{};
			return GetFileAttributesExW(a_path.c_str(), GetFileExInfoStandard, &data) ? Ticks(data.ftLastWriteTime) : 0;
		}

		std::uint64_t CreatedAt(HANDLE a_process)
		{
			FILETIME created{}, exited{}, kernel{}, user{};
			return GetProcessTimes(a_process, &created, &exited, &kernel, &user) ? Ticks(created) : 0;
		}

		/** @brief Whether the process that wrote a note still runs. */
		bool Runs(std::uint32_t a_process, std::uint64_t a_created)
		{
			const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, a_process);
			if (!process)
				return false;
			const bool runs = WaitForSingleObject(process, 0) == WAIT_TIMEOUT && CreatedAt(process) == a_created;
			CloseHandle(process);
			return runs;
		}

		std::string Lower(std::string a_text)
		{
			std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_text;
		}

		nlohmann::json ReadJson(const fs::path& a_path)
		{
			std::ifstream in(a_path, std::ios::binary);
			return in ? nlohmann::json::parse(in, nullptr, false) : nlohmann::json();
		}

		void WriteJson(const fs::path& a_path, const nlohmann::json& a_value)
		{
			std::ofstream out(a_path, std::ios::binary | std::ios::trunc);
			out << a_value.dump(1);
		}

		void WriteNote(bool a_closing)
		{
			if (!note.empty())
				WriteJson(note, { { "process", GetCurrentProcessId() }, { "started", CreatedAt(GetCurrentProcess()) }, { "closing", a_closing } });
		}

		/** @brief The fault a file in the log folder tells of. None: it is no fault's. */
		std::optional<End> FaultOf(const std::string& a_name)
		{
			if (a_name.starts_with("gpu-crash-") || a_name.ends_with("_device_fault.bin"))
				return End::DeviceLost;
			// The ledger reports a lost device, a stall and a wrong use alike.
			if (a_name.starts_with("gpuledger-") && a_name.ends_with(".json"))
				return End::Unknown;
			if (a_name.starts_with("communityshaders-hang-"))
				return End::Hang;
			if (a_name.starts_with("crash-") && a_name.ends_with(".log"))
				return End::Crash;
			return std::nullopt;
		}

		/** @brief The logs a new session overwrites. */
		bool IsLog(const std::string& a_name)
		{
			return a_name == "communityshaders.log" || a_name.ends_with("_d3d11.log") || a_name.ends_with("_dxgi.log");
		}

		/** @brief Keeps the last session's logs under names this session does not write to. */
		void KeepLogs()
		{
			std::vector<fs::path> logs;
			std::error_code error;
			for (const auto& entry : fs::directory_iterator(root, error))
				if (IsLog(Lower(entry.path().filename().string())))
					logs.push_back(entry.path());
			for (const auto& log : logs)
				fs::rename(log, log.parent_path() / log.stem().concat(kLast), error);
		}

		void ForgetLogs()
		{
			std::error_code error;
			std::vector<fs::path> logs;
			for (const auto& entry : fs::directory_iterator(root, error))
				if (entry.path().filename().string().ends_with(kLast))
					logs.push_back(entry.path());
			for (const auto& log : logs)
				fs::remove(log, error);
			fs::remove(root / kRecord, error);
		}

		/** @brief Whether a capture's folder was left because it could not be zipped. It says so itself, and would fail again. */
		bool LeftAsFolder(const fs::path& a_folder)
		{
			const auto manifest = ReadJson(a_folder / "manifest.json");
			return manifest.is_object() && manifest.contains("zip");
		}

		void Look(Found& a_found)
		{
			const auto during = [&](const fs::path& a_path) {
				const auto written = Written(a_path);
				return written != 0 && written + kSlack >= a_found.started && written <= a_found.ended + kSlack;
			};
			std::error_code error;
			for (const auto& entry : fs::directory_iterator(root, error)) {
				const auto& path = entry.path();
				const auto name = path.filename().string();
				if (entry.is_directory(error)) {
					if (!name.starts_with("CS-Capture-"))
						continue;
					if (fs::exists(fs::path(path).concat(".zip"), error))
						finished.push_back(path);
					else if (!LeftAsFolder(path))
						a_found.cutOff.push_back(path);
				} else if (name.ends_with(kLast))
					a_found.logs.push_back(path);
				else if (const auto fault = FaultOf(Lower(name)); fault && during(path))
					a_found.files.push_back({ path, *fault });
			}
			// Beside the game, where the crash dump helper writes it.
			std::array<wchar_t, 1024> game{};
			GetModuleFileNameW(nullptr, game.data(), static_cast<DWORD>(game.size()));
			if (const auto dump = fs::path(game.data()).parent_path() / L"CommunityShaders.dmp"; during(dump))
				a_found.files.push_back({ dump, End::Crash });
			std::ranges::sort(a_found.files, {}, &Evidence::kind);
			if (!a_found.files.empty())
				a_found.end = a_found.files.front().kind;
		}

		const char* NameOf(End a_end)
		{
			switch (a_end) {
			case End::DeviceLost:
				return "device-lost";
			case End::Hang:
				return "hang";
			case End::Crash:
				return "crash";
			case End::CutOff:
				return "capture-cut-off";
			default:
				return "unknown";
			}
		}

		std::string TimeText(std::uint64_t a_time)
		{
			const FILETIME time{ static_cast<DWORD>(a_time), static_cast<DWORD>(a_time >> 32) };
			SYSTEMTIME utc{};
			FileTimeToSystemTime(&time, &utc);
			return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02} UTC", utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
		}

		void CopyIn(Capture::Writer& a_writer, const fs::path& a_from, const std::string& a_to)
		{
			auto extension = Lower(a_from.extension().string());
			if (extension == ".log" || extension == ".txt" || extension == ".json") {
				if (auto text = ReadClipped(a_from))
					a_writer.Text(a_to, std::move(*text));
				else
					a_writer.Note(a_to, "failed: could not read it");
				return;
			}
			std::error_code error;
			if (const auto size = fs::file_size(a_from, error); !error && size > kLargestDump) {
				a_writer.Note(a_to, fmt::format("left out: it has {} bytes", size));
				return;
			}
			const auto to = a_writer.Folder() / a_to;
			fs::create_directories(to.parent_path(), error);
			fs::copy_file(a_from, to, fs::copy_options::overwrite_existing, error);
			a_writer.Note(a_to, error ? "failed: " + error.message() : "ok");
		}

		/** @brief Packaging worker. */
		void WriteFound(Capture::Writer& a_writer, const Found& a_found)
		{
			nlohmann::ordered_json files = nlohmann::ordered_json::array();
			for (const auto& log : a_found.logs)
				CopyIn(a_writer, log, "logs/" + log.filename().string());
			for (const auto& name : { "CommunityShaders-DCLF.ini", "CommunityShaders.env" })
				if (std::error_code error; fs::exists(root / name, error))
					if (auto text = ReadClipped(root / name))
						a_writer.Text("logs/" + std::string(name), std::move(*text));
			for (const auto& [path, kind] : a_found.files) {
				CopyIn(a_writer, path, "faults/" + path.filename().string());
				files.push_back({ { "file", path.filename().string() }, { "of", NameOf(kind) } });
			}
			for (const auto& folder : a_found.cutOff) {
				if (a_writer.Cancelled())
					return;
				const auto name = "cut-off/" + folder.filename().string();
				std::error_code error;
				fs::create_directories(a_writer.Folder() / "cut-off", error);
				fs::rename(folder, a_writer.Folder() / name, error);
				a_writer.Note(name, error ? "failed: " + error.message() : "ok, as far as it was written");
			}
			a_writer.Manifest("recovered", { { "end", NameOf(a_found.end) }, { "started", TimeText(a_found.started) }, { "foundAt", TimeText(a_found.ended) }, { "faults", std::move(files) } });
			ForgetLogs();
		}
	}

	void AtLoad()
	{
		const auto folder = logger::log_directory();
		if (!folder)
			return;
		root = *folder;
		std::error_code error;
		fs::create_directories(root, error);
		const auto path = root / kNote;
		const auto last = ReadJson(path);
		Found look{ .ended = Now() };
		bool unwell = false, kept = false;
		if (last.is_object()) {
			look.started = last.value("started", std::uint64_t{ 0 });
			if (Runs(last.value("process", 0u), look.started))
				return;
			unwell = !last.value("closing", false);
			kept = true;
			KeepLogs();
			WriteJson(root / kRecord, { { "started", look.started }, { "ended", look.ended }, { "unwell", unwell } });
		} else if (const auto record = ReadJson(root / kRecord); record.is_object()) {
			// Of an earlier session, still not packaged.
			look.started = record.value("started", std::uint64_t{ 0 });
			look.ended = record.value("ended", std::uint64_t{ 0 });
			unwell = record.value("unwell", false);
			kept = true;
		}
		note = path;
		WriteNote(false);
		std::atexit(&EndedWell);
		if (!kept)
			look.ended = 0;  // no session to look for: only the cut-off captures
		Look(look);
		if (look.files.empty() && !unwell) {
			if (kept)
				ForgetLogs();
			look.logs.clear();
			if (look.cutOff.empty())
				return;
			look.end = End::CutOff;
		}
		found = std::move(look);
	}

	void LogFound()
	{
		if (note.empty())
			logger::info("[Capture] another game uses this log folder: its last session is not looked at");
		if (found)
			logger::info("[Capture] the last session's end: {}; {} fault files, {} cut-off captures. The menu offers to package them", NameOf(found->end), found->files.size(),
				found->cutOff.size());
		if (!finished.empty())
			(void)RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "capture folders", [folders = std::exchange(finished, {})] {
				std::error_code error;
				for (const auto& folder : folders)
					fs::remove_all(folder, error);
			});
	}

	void Closing() { WriteNote(true); }

	void EndedWell()
	{
		if (!note.empty())
			DeleteFileW(note.c_str());
	}

	std::optional<End> Offered() { return found ? std::optional(found->end) : std::nullopt; }

	bool Package()
	{
		if (!found || !Capture::PackageFiles("recovery", [taken = *found](Capture::Writer& a_writer) { WriteFound(a_writer, taken); }))
			return false;
		found.reset();
		return true;
	}

	void Discard()
	{
		if (!found)
			return;
		(void)RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "last session", [folders = std::move(found->cutOff)] {
			std::error_code error;
			for (const auto& folder : folders)
				fs::remove_all(folder, error);
			ForgetLogs();
		});
		found.reset();
	}
}
