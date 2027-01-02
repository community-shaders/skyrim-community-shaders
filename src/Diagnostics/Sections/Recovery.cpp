#include "Recovery.h"

#include "RadeonPanel.h"
#include "SectionsInternal.h"

#include "Diagnostics/Capture/Capture.h"
#include "GameExit.h"
#include "RenderGraph/Async/Lanes.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Modules.h"

#include <fmt/ranges.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <vector>

namespace Diagnostics::Sections::Recovery
{
	namespace
	{
		namespace fs = std::filesystem;
		using Util::PathHelpers::ToUtf8;

		constexpr std::string_view kNote = "CommunityShaders.session", kRecord = "session.json";
		// The last session's logs and settings files, under their own names, and kRecord.
		constexpr std::string_view kKept = "CommunityShaders-LastSession";
		constexpr std::uint64_t kLargestDump = 256ull << 20;
		// In 100 ns units: a file system's times may be this much coarser than the clock.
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
			std::vector<fs::path> cutOff;
			std::vector<std::string> lostLogs;  // that could not be kept, so this session wrote over them
			fs::path amd;                       // where AMD's tool puts its dump. It outlives the game to finish it
		};

		/** @brief What the cleanup's worker could not delete. */
		struct Cleanup
		{
			std::vector<fs::path> cutOff;
			bool logs = false;
			std::atomic<bool> done{ false };
		};

		// Written by AtLoad, then the render thread's.
		std::optional<Found> found;
		std::optional<Found> leaving;      // being deleted
		std::shared_ptr<Cleanup> cleanup;  // its result
		std::vector<fs::path> finished;    // folders of captures whose zip is whole, and zips that were cut off
		fs::path root;
		std::string unreadable;  // why AtLoad gave up
		fs::path note;           // this session's. Empty: another game runs from the same folder, and the files are its own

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

		std::atomic<bool> closing{ false }, deviceLost{ false };

		void WriteNote()
		{
			if (!note.empty())
				WriteJson(note, { { "process", GetCurrentProcessId() }, { "started", CreatedAt(GetCurrentProcess()) }, { "closing", closing.load() }, { "deviceLost", deviceLost.load() } });
		}

		/** @brief The fault a file in the log folder tells of, by its lower-case name. */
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

		/** @brief Moves the last session's logs away, which this one would overwrite. The settings files stay, and are copied. Returns those that could
		 *  not be kept, with the reason. */
		std::vector<std::string> KeepLogs()
		{
			std::vector<std::string> lost;
			std::vector<fs::path> files;
			std::error_code error;
			for (const auto& entry : fs::directory_iterator(root, error))
				if (IsLogFile(Util::ToLower(ToUtf8(entry.path().filename()))))
					files.push_back(entry.path());
			fs::create_directories(root / kKept, error);
			for (const auto& file : files) {
				const auto kept = root / kKept / file.filename();
				const bool moves = Util::ToLower(ToUtf8(file.extension())) == ".log";
				if (moves)
					fs::rename(file, kept, error);
				// A file that another program has open can often still be copied.
				if (!moves || error)
					fs::copy_file(file, kept, fs::copy_options::overwrite_existing, error);
				if (error)
					lost.push_back(fmt::format("{}: {}", ToUtf8(file.filename()), error.message()));
			}
			return lost;
		}

		/** @brief False too when it cannot be told. */
		bool Gone(const fs::path& a_path)
		{
			std::error_code error;
			return !fs::exists(a_path, error) && !error;
		}

		void ForgetLogs()
		{
			std::error_code error;
			fs::remove_all(root / kKept, error);
		}

		/** @brief It could not be zipped, and would fail again. */
		bool LeftAsFolder(const fs::path& a_folder)
		{
			const auto manifest = ReadJson(a_folder / "manifest.json");
			return manifest.is_object() && manifest.contains("zip");
		}

		/** @brief The dump of AMD's tool and its summaries, as far as they are written. */
		std::vector<fs::path> AmdDump(const fs::path& a_folder)
		{
			std::vector<fs::path> files;
			std::error_code error;
			for (const auto& entry : fs::directory_iterator(a_folder, error)) {
				const auto name = Util::ToLower(ToUtf8(entry.path().filename()));
				if (!name.starts_with("cli.") && (name.ends_with(".rgd") || name.ends_with(".txt") || name.ends_with(".json")))
					files.push_back(entry.path());
			}
			return files;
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
				const auto name = ToUtf8(path.filename());
				if (entry.is_directory(error)) {
					if (!name.starts_with("CS-Capture-"))
						continue;
					if (fs::exists(fs::path(path).concat(".zip"), error))
						finished.push_back(path);
					else if (!LeftAsFolder(path))
						a_found.cutOff.push_back(path);
				} else if (name.starts_with("unfinished-CS-Capture-")) {
					// The folder it was made from is still there, unless the player deleted it.
					finished.push_back(path);
				} else if (const auto fault = FaultOf(Util::ToLower(name)); fault && during(path))
					a_found.files.push_back({ path, *fault });
			}
			for (const auto& entry : fs::directory_iterator(root / Radeon::kFolder, error))
				if (during(entry.path() / "cli.json"))
					a_found.amd = entry.path();
			// Beside the game, where the crash dump helper writes it.
			if (const auto dump = fs::path(Util::ModulePath(::GetModuleHandleW(nullptr))).parent_path() / L"CommunityShaders.dmp"; during(dump))
				a_found.files.push_back({ dump, End::Crash });
			std::ranges::sort(a_found.files, {}, &Evidence::kind);
			if (!AmdDump(a_found.amd).empty())
				a_found.end = End::DeviceLost;
			else if (!a_found.files.empty())
				a_found.end = a_found.files.front().kind;
		}

		const char* NameOf(End a_end)
		{
			constexpr std::array kNames{ "device-lost", "hang", "crash", "capture-cut-off", "unknown" };
			static_assert(kNames.size() == static_cast<std::size_t>(End::Unknown) + 1);
			return kNames[static_cast<std::size_t>(a_end)];
		}

		std::string TimeText(std::uint64_t a_time)
		{
			const FILETIME time{ static_cast<DWORD>(a_time), static_cast<DWORD>(a_time >> 32) };
			SYSTEMTIME utc{};
			FileTimeToSystemTime(&time, &utc);
			return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02} UTC", utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
		}

		/** @brief False when the file is not in the capture. */
		bool CopyIn(Capture::Writer& a_writer, const fs::path& a_from, const std::string& a_to)
		{
			auto extension = Util::ToLower(ToUtf8(a_from.extension()));
			if (extension == ".log" || extension == ".txt" || extension == ".json") {
				if (auto text = ReadClipped(a_from))
					return a_writer.Text(a_to, std::move(*text));
				a_writer.Note(a_to, "failed: could not read it");
				return false;
			}
			std::error_code error;
			if (const auto size = fs::file_size(a_from, error); !error && size > kLargestDump) {
				a_writer.Note(a_to, fmt::format("left out: it has {} bytes", size));
				return false;
			}
			const auto to = a_writer.Folder() / Util::PathHelpers::FromUtf8(a_to);
			fs::create_directories(to.parent_path(), error);
			fs::copy_file(a_from, to, fs::copy_options::overwrite_existing, error);
			a_writer.Note(a_to, error ? "failed: " + error.message() : "ok");
			return !error;
		}

		/** @brief Copies as much of a cut-off capture's folder as can be read. False when a part is missing. */
		bool CopyCutOff(Capture::Writer& a_writer, const fs::path& a_folder)
		{
			const auto to = a_writer.Folder() / "cut-off" / a_folder.filename();
			std::error_code error, failed;
			fs::create_directories(to, failed);
			fs::recursive_directory_iterator at(a_folder, error);
			for (; !error && at != fs::recursive_directory_iterator(); at.increment(error)) {
				if (a_writer.Cancelled())
					return false;
				const auto target = to / at->path().lexically_relative(a_folder);
				std::error_code one;
				if (at->is_directory(one))
					fs::create_directories(target, one);
				else if (!one)
					fs::copy_file(at->path(), target, fs::copy_options::overwrite_existing, one);
				if (one && !failed)
					failed = one;
			}
			if (error)
				failed = error;
			a_writer.Note("cut-off/" + ToUtf8(a_folder.filename()), failed ? "failed: not all of it could be copied: " + failed.message() : "ok, as far as it was written");
			return !failed;
		}

		/** @brief True when everything that is deleted once the zip is whole is in the capture. Packaging worker. */
		bool WriteFound(Capture::Writer& a_writer, const Found& a_found)
		{
			nlohmann::ordered_json files = nlohmann::ordered_json::array();
			// The logs first: the next start keeps only the newest session's, and finds these in the folder if the game ends before the zip.
			bool whole = WriteLogs(a_writer, root / kKept);
			// They are gone, so they don't count.
			if (!a_found.lostLogs.empty())
				a_writer.Note("logs/ of the last session", fmt::format("failed: not kept at the start: {}", fmt::join(a_found.lostLogs, "; ")));
			WriteVariantLists(a_writer);
			for (const auto& [path, kind] : a_found.files) {
				// These are never deleted, so a missing one does not count.
				(void)CopyIn(a_writer, path, "faults/" + ToUtf8(path.filename()));
				files.push_back({ { "file", ToUtf8(path.filename()) }, { "of", NameOf(kind) } });
			}
			for (const auto& path : AmdDump(a_found.amd)) {
				(void)CopyIn(a_writer, path, "faults/" + ToUtf8(path.filename()));
				files.push_back({ { "file", ToUtf8(path.filename()) }, { "of", NameOf(End::DeviceLost) } });
			}
			for (const auto& folder : a_found.cutOff) {
				if (a_writer.Cancelled())
					return false;
				whole &= CopyCutOff(a_writer, folder);
			}
			a_writer.Manifest("recovered", { { "end", NameOf(a_found.end) }, { "started", TimeText(a_found.started) }, { "foundAt", TimeText(a_found.ended) }, { "faults", std::move(files) } });
			return whole;
		}
	}

	/** @brief Throws on a note whose values have other types than ours. */
	static void ReadLast()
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
		bool unwell = false, kept = false, lost = false;
		if (last.is_object()) {
			look.started = last.value("started", std::uint64_t{ 0 });
			if (Runs(last.value("process", 0u), look.started))
				return;
			lost = last.value("deviceLost", false);
			unwell = lost || !last.value("closing", false);
			kept = true;
			// Of the session before, which nobody packaged.
			ForgetLogs();
			look.lostLogs = KeepLogs();
			WriteJson(root / kKept / kRecord, { { "started", look.started }, { "ended", look.ended }, { "unwell", unwell }, { "deviceLost", lost } });
		} else if (const auto record = ReadJson(root / kKept / kRecord); record.is_object()) {
			// Of an earlier session, still not packaged.
			look.started = record.value("started", std::uint64_t{ 0 });
			look.ended = record.value("ended", std::uint64_t{ 0 });
			unwell = record.value("unwell", false);
			lost = record.value("deviceLost", false);
			kept = true;
		}
		note = path;
		WriteNote();
		GameExit::OnExit(&EndedWell);
		if (!kept)
			look.ended = 0;  // no session to look for: only the cut-off captures
		Look(look);
		if (lost)
			look.end = End::DeviceLost;
		if (look.files.empty() && !unwell) {
			if (kept)
				ForgetLogs();
			if (look.cutOff.empty())
				return;
			look.end = End::CutOff;
		}
		found = std::move(look);
	}

	void AtLoad()
	{
		// This runs before the log exists and before anything catches. A damaged note must not end the start.
		try {
			ReadLast();
		} catch (const std::exception& e) {
			unreadable = e.what();
			if (root.empty())
				return;
			std::error_code error;
			fs::remove(root / kNote, error);
			fs::remove(root / kKept / kRecord, error);
			// This session still needs its own note, or nothing is offered after a crash of it.
			if (note.empty()) {
				note = root / kNote;
				GameExit::OnExit(&EndedWell);
			}
			WriteNote();
		}
	}

	void LogFound()
	{
		if (!unreadable.empty())
			logger::warn("[Capture] the last session's end could not be read: {}", unreadable);
		else if (note.empty())
			logger::info("[Capture] another game uses this log folder: its last session is not looked at");
		if (found)
			logger::info("[Capture] the last session's end: {}; {} fault files, {} cut-off captures. The menu offers to package them", NameOf(found->end), found->files.size(),
				found->cutOff.size());
		if (found && !found->lostLogs.empty())
			logger::warn("[Capture] logs of the last session could not be kept: {}", fmt::format("{}", fmt::join(found->lostLogs, "; ")));
		if (!finished.empty())
			(void)RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "capture folders", [folders = std::exchange(finished, {})] {
				std::error_code error;
				for (const auto& folder : folders)
					fs::remove_all(folder, error);
			});
	}

	void Closing()
	{
		closing.store(true);
		WriteNote();
	}

	void NoteDeviceLost()
	{
		deviceLost.store(true);
		WriteNote();
	}

	void EndedWell()
	{
		if (!note.empty())
			DeleteFileW(note.c_str());
	}

	/** @brief Offers again what the cleanup could not delete. Render thread. */
	static void TakeCleanup()
	{
		if (!cleanup || !cleanup->done.load(std::memory_order_acquire))
			return;
		const auto left = std::exchange(cleanup, nullptr);
		auto taken = std::exchange(leaving, std::nullopt);
		if (left->cutOff.empty() && !left->logs)
			return;
		logger::warn("[Capture] not all files of the last session could be deleted, so they are offered again");
		taken->cutOff = std::move(left->cutOff);
		found = std::move(taken);
	}

	std::optional<End> Offered()
	{
		TakeCleanup();
		return found ? std::optional(found->end) : std::nullopt;
	}

	bool Package()
	{
		TakeCleanup();
		if (!found)
			return false;
		// The worker writes it, and the render thread reads it once the packaging is done.
		const auto whole = std::make_shared<bool>(false);
		return Capture::PackageFiles(
			"recovery", [taken = *found, whole](Capture::Writer& a_writer) { *whole = WriteFound(a_writer, taken); },
			[whole] {
				if (*whole)
					Discard();
				else
					logger::warn("[Capture] the zip lacks a part of the last session's files, so they are kept and still offered");
			});
	}

	void Discard()
	{
		if (!found)
			return;
		const auto result = std::make_shared<Cleanup>();
		if (!RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "last session", [folders = found->cutOff, result] {
				std::error_code error;
				for (const auto& folder : folders) {
					fs::remove_all(folder, error);
					if (!Gone(folder))
						result->cutOff.push_back(folder);
				}
				ForgetLogs();
				result->logs = !Gone(root / kKept);
				result->done.store(true, std::memory_order_release);
			})) {
			logger::warn("[Capture] the files of the last session could not be deleted now, so they are still offered");
			return;
		}
		leaving = std::exchange(found, std::nullopt);
		cleanup = result;
	}
}
