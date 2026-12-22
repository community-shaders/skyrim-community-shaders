// The packaging: every section's files, the redaction, the manifest, and the zip made with Windows' tar.exe. Packaging worker.

#include "Session.h"

#include <algorithm>
#include <array>
#include <cctype>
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
		// The files the redaction reads: what a section writes itself, without the Writer.
		constexpr std::array<std::string_view, 9> kTextFiles{ ".txt", ".csv", ".tsv", ".json", ".jsonl", ".log", ".ini", ".env", ".md" };

		std::string Lower(std::string a_text)
		{
			std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_text;
		}

		void ReplaceAll(std::string& a_text, const std::string& a_lowerNeedle, std::string_view a_with)
		{
			const auto lower = Lower(a_text);
			auto at = lower.find(a_lowerNeedle);
			if (at == std::string::npos)
				return;
			std::string out;
			out.reserve(a_text.size());
			std::size_t from = 0;
			for (; at != std::string::npos; at = lower.find(a_lowerNeedle, from)) {
				out.append(a_text, from, at - from).append(a_with);
				from = at + a_lowerNeedle.size();
			}
			out.append(a_text, from);
			a_text = std::move(out);
		}

		std::string ToUtf8(const std::wstring& a_text)
		{
			const int size = WideCharToMultiByte(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), nullptr, 0, nullptr, nullptr);
			std::string out(static_cast<std::size_t>(size), '\0');
			WideCharToMultiByte(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), out.data(), size, nullptr, nullptr);
			return out;
		}

		/** @brief The profile path as text files spell it: as Windows does, inside a JSON string, and with forward slashes. */
		std::vector<std::string> ProfileSpellings()
		{
			wchar_t value[MAX_PATH]{};
			const auto length = GetEnvironmentVariableW(L"USERPROFILE", value, MAX_PATH);
			if (!length || length >= MAX_PATH)
				return {};
			const auto profile = Lower(ToUtf8(std::wstring(value, length)));
			std::string escaped, forward = profile;
			for (const char c : profile)
				escaped.append(c == '\\' ? 2 : 1, c);
			std::ranges::replace(forward, '\\', '/');
			return { escaped, profile, forward };
		}

		/**
		 * @brief Zips a_dir with Windows' tar.exe, from Windows 10 1803. Returns empty on success, or why not.
		 * The folder is archived by its name from its parent, so every entry is under "<capture name>/". Archived as "." from inside
		 * it, every entry started with "./", and Windows' Explorer cannot open a zip whose root folder is named ".".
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
			std::wstring command = L"\"" + tar.wstring() + L"\" -a -c -f \"" + a_zip.wstring() + L"\" -C \"" + dir.parent_path().wstring() + L"\" \"" +
			                       dir.filename().wstring() + L"\"";
			STARTUPINFOW startup{ sizeof(startup) };
			PROCESS_INFORMATION process{};
			if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &process))
				return std::format("tar.exe did not start (error {})", GetLastError());
			// It ends with the game, so that nothing holds the folder and the zip at the next start.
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
			limit = section.maxBytes;
			written = 0;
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

		/** @brief Redacts the text files that were not written through Text. */
		void RedactTheRest()
		{
			std::error_code error;
			for (auto at = std::filesystem::recursive_directory_iterator(session.Dir(), error); !error && at != std::filesystem::recursive_directory_iterator(); at.increment(error)) {
				const auto name = at->path().lexically_relative(session.Dir()).generic_string();
				if (!at->is_regular_file() || redacted.contains(name) || !std::ranges::contains(kTextFiles, Lower(at->path().extension().string())))
					continue;
				std::string text;
				{
					std::ifstream in(at->path(), std::ios::binary);
					text.assign(std::istreambuf_iterator<char>(in), {});
				}
				if (auto clean = Redact(text); clean != text && !WriteFile(at->path(), clean))
					Note(name, "failed: could not redact the file, so it is left out");
			}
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
			// A section's text may hold bytes that are no UTF-8 (a mod's file name): they are replaced.
			WriteFile(s.Dir() / "manifest.json", j.dump(1, ' ', false, nlohmann::json::error_handler_t::replace));
		}

	private:
		/** @brief False when the file could not be written. What there is of it is removed. */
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
			if (limit && written + a_bytes.size() > limit) {
				Note(std::string(section), std::format("left out: with its {} bytes the section is over its limit of {}", a_bytes.size(), limit));
				return false;
			}
			const bool ok = WriteFile(session.Dir() / std::filesystem::path(a_file), a_bytes);
			if (ok)
				written += a_bytes.size();
			Note(std::string(section), ok ? "ok" : "failed: could not write the file");
			return ok;
		}

		Session& session;
		nlohmann::json manifest = nlohmann::json::object();
		std::unordered_set<std::string> redacted;  // by path in the folder
		std::uint64_t limit = 0, written = 0;      // the section's
	};

	std::string Redact(std::string a_text)
	{
		static const auto spellings = ProfileSpellings();
		for (const auto& spelling : spellings)
			ReplaceAll(a_text, spelling, "%USERPROFILE%");
		return a_text;
	}

	std::filesystem::path UnfinishedZip(const std::filesystem::path& a_folder)
	{
		return a_folder.parent_path() / ("unfinished-" + a_folder.filename().string() + ".zip");
	}

	void Package(Session& a_session)
	{
		auto& s = a_session;
		Packager packager(s);
		for (auto& section : s.sections) {
			if (s.Cancelled())
				return;
			if (section.Live())
				packager.Add(section);
		}
		if (std::filesystem::exists(s.Dir() / "capture.log"))
			packager.Note("capture.log", "ok");
		packager.RedactTheRest();
		packager.WriteManifest({});
		const auto zip = std::filesystem::path(s.Dir()).concat(".zip");
		// It gets its name once it is whole: a game that ends meanwhile leaves the folder and no zip that looks finished.
		const auto unfinished = UnfinishedZip(s.Dir());
		auto zipError = Zip(s.Dir(), unfinished);
		std::error_code error;
		if (s.Cancelled()) {
			std::filesystem::remove(unfinished, error);
			return;
		}
		if (zipError.empty()) {
			std::filesystem::rename(unfinished, zip, error);
			if (error)
				zipError = "the zip could not get its name: " + error.message();
		} else
			std::filesystem::remove(unfinished, error);
		if (!zipError.empty()) {
			s.error = zipError + "; the capture is left as a folder";
			s.result = s.Dir();
			packager.WriteManifest(zipError);
			return;
		}
		std::filesystem::remove_all(s.Dir(), error);
		s.result = zip;
		if (s.fromMenu)
			TheHost().deliver(zip);
	}
}
