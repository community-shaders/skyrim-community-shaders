// The packaging: every section's files, the redaction, the manifest, and the zip made with Windows' tar.exe. Packaging worker.

#include "Helpers.h"
#include "Session.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <exception>
#include <format>
#include <fstream>
#include <iterator>
#include <unordered_set>

#include <Windows.h>

namespace Diagnostics::Capture
{
	namespace
	{
		// What the redaction reads of the files a section wrote itself.
		constexpr std::array<std::string_view, 9> kTextFiles{ ".txt", ".csv", ".tsv", ".json", ".jsonl", ".log", ".ini", ".env", ".md" };

		/**
		 * @brief Zips a_dir with Windows' tar.exe (Windows 10 1803). a_zip is beside a_dir. Returns empty on success, or why not.
		 * tar.exe turns its arguments into the system's code page and cannot open a path with other letters, such as those of a user
		 * name. So it starts in the parent folder and gets only the capture's own names, which are ASCII.
		 * The folder is archived by its name: archived as ".", every entry starts with "./", which Windows' Explorer cannot open.
		 */
		std::string Zip(const std::filesystem::path& a_dir, const std::filesystem::path& a_zip)
		{
			wchar_t system[MAX_PATH]{};
			GetSystemDirectoryW(system, MAX_PATH);
			const auto tar = std::filesystem::path(system) / L"tar.exe";
			if (!std::filesystem::exists(tar))
				return "tar.exe is not on this system";
			auto dir = a_dir.lexically_normal();
			if (!dir.has_filename())
				dir = dir.parent_path();
			const auto parent = dir.parent_path();
			assert(a_zip.lexically_normal().parent_path() == parent);
			std::wstring command = L"\"" + tar.wstring() + L"\" -a -c -f \"" + a_zip.filename().wstring() + L"\" \"" + dir.filename().wstring() + L"\"";
			STARTUPINFOW startup{ sizeof(startup) };
			PROCESS_INFORMATION process{};
			if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, parent.c_str(), &startup, &process))
				return std::format("tar.exe did not start (error {})", GetLastError());
			// It ends with the game, so that nothing holds the files at the next start.
			const HANDLE job = CreateJobObjectW(nullptr, nullptr);
			JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
			limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
			if (job) {
				SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
				AssignProcessToJobObject(job, process.hProcess);
			}
			ResumeThread(process.hThread);
			const auto waited = WaitForSingleObject(process.hProcess, 120'000);
			DWORD exitCode = 1;
			GetExitCodeProcess(process.hProcess, &exitCode);
			CloseHandle(process.hThread);
			CloseHandle(process.hProcess);
			if (job)
				CloseHandle(job);
			if (waited != WAIT_OBJECT_0)
				return "tar.exe took longer than two minutes";
			return exitCode == 0 ? std::string{} : std::format("tar.exe failed (exit code {})", exitCode);
		}
	}

	/** @brief The capture's packaging, and the Writer each section's Write gets. */
	class Packager final : public Writer
	{
	public:
		explicit Packager(Session& a_session) :
			session(a_session) {}

		std::uint32_t Id() const override { return session.id; }
		const Keys& Start() const override { return session.startKeys; }
		const Keys& End() const override { return session.endKeys; }
		const std::filesystem::path& Folder() const override { return session.Dir(); }
		void Note(std::string a_section, std::string a_state) override { session.notes.emplace_back(std::move(a_section), std::move(a_state)); }
		void Manifest(std::string a_key, nlohmann::json a_value) override { manifest[std::move(a_key)] = std::move(a_value); }
		bool Cancelled() const override { return session.Cancelled(); }

		bool Text(std::string_view a_file, std::string a_text, std::string_view a_section) override
		{
			redacted.emplace(a_file);
			return Put(a_file, Redact(std::move(a_text)), a_section);
		}

		bool Binary(std::string_view a_file, std::string_view a_bytes, std::string_view a_section) override
		{
			redacted.emplace(a_file);
			return Put(a_file, a_bytes, a_section);
		}

		void Add(Running& a_section)
		{
			const auto& section = a_section.entry->section;
			try {
				for (const auto& answer : a_section.answers) {
					for (auto& file : answer->files)
						Text(file.file, std::move(file.text), file.section);
					for (auto& [name, state] : answer->notes)
						Note(name, state);
				}
				a_section.entry->contributor->Write(*this);
			} catch (const std::exception& e) {
				Note(section.name, std::format("failed in Write: {}", e.what()));
			} catch (...) {
				Note(section.name, "failed in Write");
			}
		}

		/** @brief Redacts the text files that sections wrote themselves. False when a file that may name the user is still in the folder. */
		bool RedactTheRest()
		{
			std::error_code error;
			std::vector<std::filesystem::path> files;
			for (auto at = std::filesystem::recursive_directory_iterator(session.Dir(), error); !error && at != std::filesystem::recursive_directory_iterator(); at.increment(error))
				files.push_back(at->path());
			if (error)
				return false;
			bool all = true;
			for (const auto& path : files) {
				const auto name = Utf8(path.lexically_relative(session.Dir()).generic_wstring());
				if (!std::ranges::contains(kTextFiles, Lower(Utf8(path.extension()))) || redacted.contains(name) || std::filesystem::is_directory(path, error))
					continue;
				std::string text;
				bool ok = false;
				{
					std::ifstream in(path, std::ios::binary);
					text.assign(std::istreambuf_iterator<char>(in), {});
					ok = in.is_open() && text.size() == std::filesystem::file_size(path, error);
				}
				if (auto clean = ok ? Redact(text) : std::string{}; ok && clean != text)
					ok = WriteFile(path, clean);
				if (ok)
					continue;
				Note(name, "failed: could not redact the file, so it is left out");
				session.leftOut = true;
				std::filesystem::remove(path, error);
				all = all && !std::filesystem::exists(path, error) && !error;
			}
			return all;
		}

		void WriteManifest(std::string_view a_zipError)
		{
			const auto& s = session;
			auto j = manifest;
			j["format"] = 1;
			j["capture"] = s.id;
			j["seconds"] = s.seconds;
			j["fromMenu"] = s.fromMenu;
			j["startFrame"] = s.startKeys.frame;
			j["endFrame"] = s.endKeys.frame;
			j["renderFrames"] = { s.startKeys.renderFrame, s.endKeys.renderFrame };
			j["started"] = std::format("{:%Y-%m-%d %H:%M:%S} UTC", std::chrono::floor<std::chrono::seconds>(s.startWall));
			j["windowSeconds"] = std::chrono::duration<double>(s.end - s.start).count();
			auto sections = nlohmann::json::object();
			for (const auto& [name, state] : s.notes)
				sections[name] = Redact(state);
			j["sections"] = std::move(sections);
			if (!a_zipError.empty())
				j["zip"] = a_zipError;
			WriteFile(s.Dir() / "manifest.json", Redact(JsonText(j)));
		}

	private:
		/** @brief On failure, what there is of the file is removed. */
		static bool WriteFile(const std::filesystem::path& a_path, std::string_view a_bytes)
		{
			std::error_code error;
			std::filesystem::create_directories(a_path.parent_path(), error);
			std::ofstream out(a_path, std::ios::binary);
			out.write(a_bytes.data(), static_cast<std::streamsize>(a_bytes.size()));
			out.close();
			if (out)
				return true;
			std::filesystem::remove(a_path, error);
			return false;
		}

		bool Put(std::string_view a_file, std::string_view a_bytes, std::string_view a_section)
		{
			const auto section = a_section.empty() ? a_file : a_section;
			const bool ok = WriteFile(session.Dir() / std::filesystem::path(std::u8string(a_file.begin(), a_file.end())), a_bytes);
			Note(std::string(section), ok ? "ok" : "failed: could not write the file");
			return ok;
		}

		Session& session;
		nlohmann::json manifest = nlohmann::json::object();
		std::unordered_set<std::string> redacted;  // by path in the folder
	};

	std::filesystem::path UnfinishedZip(const std::filesystem::path& a_folder)
	{
		return a_folder.parent_path() / (L"unfinished-" + a_folder.filename().wstring() + L".zip");
	}

	void Package(Session& a_session)
	{
		auto& s = a_session;
		Packager packager(s);
		for (const bool last : { false, true })
			for (auto& section : s.sections) {
				if (s.Cancelled())
					return;
				if (section.Live() && section.entry->section.writesLast == last)
					packager.Add(section);
			}
		if (std::filesystem::exists(s.Dir() / "capture.log"))
			packager.Note("capture.log", "ok");
		const bool redacted = packager.RedactTheRest();
		packager.WriteManifest({});
		const auto zip = std::filesystem::path(s.Dir()).concat(".zip");
		// It gets its name once it is whole, so a game that ends meanwhile leaves no zip that looks finished.
		const auto unfinished = UnfinishedZip(s.Dir());
		auto zipError = redacted ? Zip(s.Dir(), unfinished) : std::string("a file that may hold your user name could not be cleaned");
		std::error_code error;
		if (s.Cancelled()) {
			std::filesystem::remove(unfinished, error);
			return;
		}
		if (zipError.empty()) {
			std::filesystem::rename(unfinished, zip, error);
			if (error)
				zipError = "the zip could not get its name: " + error.message();
		}
		if (!zipError.empty()) {
			std::filesystem::remove(unfinished, error);
			s.error = zipError + "; the capture is left as a folder";
			s.result = s.Dir();
			packager.WriteManifest(zipError);
			return;
		}
		std::filesystem::remove_all(s.Dir(), error);
		s.result = zip;
		// A cancel this late removes the zip with the folder.
		if (s.fromMenu && !s.Cancelled())
			TheHost().deliver(zip);
	}
}
