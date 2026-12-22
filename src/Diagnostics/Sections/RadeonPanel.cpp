// The AMD GPU capture: starts AMD's Radeon Developer Panel command line tool beside the game, reads its output, and adds its
// files to the diagnostic capture (RadeonPanel.h).

#include "RadeonPanel.h"

#include "Diagnostics/Capture/Section.h"
#include "DxvkLoader.h"
#include "Features/GraphicsAPI.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Utils/FileSystem.h"
#include "Utils/Switches.h"
#include "Utils/UI.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <fstream>
#include <optional>
#include <thread>

#define I18N_KEY_PREFIX "menu.capture.amd."

namespace Diagnostics::Sections::Radeon
{
	namespace
	{
		// A tool that prints nothing holds the game's start no longer than this.
		constexpr auto kReadyTimeout = std::chrono::seconds(15);
		// A long session's memory trace takes a while to write.
		constexpr auto kResultTimeout = std::chrono::minutes(3);
		constexpr DWORD kQuitTimeoutMs = 3000;
		// A file larger than this stays where the tool wrote it, and the manifest names it.
		constexpr std::uintmax_t kZipLimit = 512ull << 20;
		// Session folders kept, this one included. Memory traces are large.
		constexpr std::size_t kKeptSessions = 4;
		// The tail of the tool's output kept for the capture.
		constexpr std::size_t kOutputKept = 256u << 10;
		constexpr const wchar_t* kToolFolder = L"RadeonDeveloperPanel";
		constexpr const wchar_t* kToolExe = L"RadeonDeveloperPanelCLI.exe";

		enum class State : std::uint8_t
		{
			Off,          // the setting is Off
			NotAmd,       // no AMD display adapter
			NoD3D11,      // System Direct3D 11, which AMD's tool cannot capture
			NotFound,     // the tool is not installed
			StartFailed,  // it did not start, or could not start its capture API
			Starting,     // started, no ready line yet
			Listening,    // waiting for the game's device to connect
			Connected,    // the driver connected
			Exited,
		};

		/** @brief The tool's reply to a capture request: the file it saved, or a failure. */
		struct Result
		{
			std::filesystem::path path;  // empty on failure
			std::string line;
		};

		struct Tool
		{
			std::mutex mutex;
			std::condition_variable changed;
			State state = State::Off;
			std::string detail;             // the connected process, or why it failed
			std::uint32_t connections = 0;  // the process's connections: more than one restarts a memory trace
			std::uint32_t exitCode = 0;
			std::vector<Result> results;  // capture replies, in order
			std::string output;           // the tail of its output
			std::filesystem::path dir;    // this session's folder
			std::filesystem::path previousDir;
			// The capture whose file is awaited: its id, whether the request went out, and the replies before it.
			std::uint32_t captureId = 0;
			bool requested = false;
			std::size_t resultsBefore = 0;

			std::mutex writeMutex;  // the tool's input
			HANDLE process = nullptr;
			HANDLE job = nullptr;
			HANDLE input = nullptr;
			HANDLE outputPipe = nullptr;
		};

		// Never destroyed: the reader thread may still run while statics are destroyed at exit.
		Tool& Get()
		{
			static auto* tool = new Tool();
			return *tool;
		}

		Mode g_session = Mode::Off;   // this launch's mode
		Mode g_selected = Mode::Off;  // the menu's choice, for the next launch

		const char* Key(Mode a_mode)
		{
			switch (a_mode) {
			case Mode::Profile:
				return "profile";
			case Mode::Memory:
				return "memory";
			case Mode::Crash:
				return "crash";
			case Mode::ProfileTraced:
				return "profile-traced";
			default:
				return "off";
			}
		}

		/** @brief The mode a key names, ignoring ASCII case and surrounding whitespace; nullopt when it names none. */
		std::optional<Mode> FromKey(std::string_view a_key)
		{
			constexpr std::string_view kSpace = " \t\r\n";
			const auto first = a_key.find_first_not_of(kSpace);
			if (first == std::string_view::npos)
				return std::nullopt;
			a_key = a_key.substr(first, a_key.find_last_not_of(kSpace) - first + 1);
			for (int i = 0; i < static_cast<int>(Mode::Count); ++i) {
				const std::string_view key = Key(static_cast<Mode>(i));
				if (a_key.size() == key.size() && _strnicmp(a_key.data(), key.data(), key.size()) == 0)
					return static_cast<Mode>(i);
			}
			return std::nullopt;
		}

		std::filesystem::path SettingPath() { return Util::PathHelpers::GetCommunityShaderPath() / "AmdGpuCapture.json"; }

		/** @brief The mode: CS_AMD_GPU_CAPTURE when set (tests), else the menu's choice in AmdGpuCapture.json, else Off. */
		Mode ReadSetting(bool& a_fromSwitch)
		{
			a_fromSwitch = false;
			if (const auto value = ::Switches::Find("CS_AMD_GPU_CAPTURE")) {
				if (const auto mode = FromKey(*value)) {
					a_fromSwitch = true;
					return *mode;
				}
				logger::warn("[AMD capture] CS_AMD_GPU_CAPTURE={} is not off, profile, profile-traced, memory or crash; ignored", *value);
			}
			const auto path = SettingPath();
			std::error_code error;
			if (!std::filesystem::exists(path, error))
				return Mode::Off;
			const auto settings = Util::FileHelpers::ReadJsonObject(path, "AMD GPU capture");
			if (!settings)
				return Mode::Off;
			const auto found = settings->find("Mode");
			if (found == settings->end() || !found->is_string())
				return Mode::Off;
			if (const auto mode = FromKey(found->get<std::string>()))
				return *mode;
			logger::warn("[AMD capture] {}: Mode {} is not off, profile, profile-traced, memory or crash; the capture is off", path.string(), found->get<std::string>());
			return Mode::Off;
		}

		void SaveSetting(Mode a_mode)
		{
			json settings = json::object();
			settings["Mode"] = Key(a_mode);
			if (Util::FileHelpers::WriteJsonAtomically(SettingPath(), settings, 1, "AMD GPU capture"))
				logger::info("[AMD capture] {} saved for the next launch", Key(a_mode));
		}

		/** @brief The manifest's and the log's name for a state. */
		std::string StateText(State a_state, const std::string& a_detail, std::uint32_t a_exitCode)
		{
			switch (a_state) {
			case State::Off:
				return "off";
			case State::NotAmd:
				return "not started: no AMD display adapter";
			case State::NoD3D11:
				return "not started: AMD's tool cannot capture Direct3D 11";
			case State::NotFound:
				return "not started: RadeonDeveloperPanelCLI.exe is not installed";
			case State::StartFailed:
				return "failed to start: " + a_detail;
			case State::Starting:
				return "running, it never said it was ready";
			case State::Listening:
				// In crash mode the tool holds its output back until a crash, so its connection is never seen.
				return g_session == Mode::Crash ? "running; crash mode shows no connection until a crash" : "running, no graphics device connected";
			case State::Connected:
				return "running, connected to " + a_detail + (Get().connections > 1 ? fmt::format(" ({} connections)", Get().connections) : std::string());
			case State::Exited:
				return fmt::format("exited with code {}", a_exitCode);
			}
			return {};
		}

		enum class Vendor : std::uint8_t
		{
			Amd,
			Other,
			Unknown,
		};

		/** @brief Whether a display adapter is AMD's (PCI vendor 1002), from the display devices: no graphics API is touched. */
		Vendor DisplayVendor()
		{
			bool any = false;
			for (DWORD i = 0;; ++i) {
				DISPLAY_DEVICEW device{};
				device.cb = sizeof(device);
				if (!EnumDisplayDevicesW(nullptr, i, &device, 0))
					break;
				std::wstring id = device.DeviceID;
				std::ranges::transform(id, id.begin(), [](wchar_t c) { return static_cast<wchar_t>(towupper(c)); });
				if (id.rfind(L"PCI\\", 0) != 0)
					continue;
				any = true;
				if (id.find(L"VEN_1002") != std::wstring::npos)
					return Vendor::Amd;
			}
			return any ? Vendor::Other : Vendor::Unknown;
		}

		std::string Stamp()
		{
			const auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
			std::tm local{};
			localtime_s(&local, &t);
			char text[32]{};
			std::strftime(text, sizeof(text), "%Y%m%d-%H%M%S", &local);
			return text;
		}

		std::uint64_t Ticks(FILETIME a_time) { return (static_cast<std::uint64_t>(a_time.dwHighDateTime) << 32) | a_time.dwLowDateTime; }

		/**
		 * @brief Stops a tool an earlier session left running. In crash mode it outlives the game to finish a dump, and it would
		 * otherwise connect to this game before this session's tool. Its process id and start time are in its folder's cli.json.
		 */
		void StopLeftovers(const std::filesystem::path& a_root)
		{
			std::error_code error;
			for (const auto& entry : std::filesystem::directory_iterator(a_root, error)) {
				const auto file = entry.path() / "cli.json";
				if (!std::filesystem::exists(file, error))
					continue;
				const auto info = Util::FileHelpers::ReadJsonObject(file, "AMD GPU capture tool");
				if (!info || !info->contains("pid") || !info->contains("created") || !(*info)["pid"].is_number_unsigned() || !(*info)["created"].is_number_unsigned())
					continue;
				const auto pid = (*info)["pid"].get<std::uint32_t>();
				const auto created = (*info)["created"].get<std::uint64_t>();
				const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
				if (!process)
					continue;
				FILETIME start{}, exited{}, kernel{}, user{};
				// The same id and start time: the tool itself, not a later process that reused its id.
				if (GetProcessTimes(process, &start, &exited, &kernel, &user) && Ticks(start) == created && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
					TerminateProcess(process, 0);
					WaitForSingleObject(process, kQuitTimeoutMs);
					logger::info("[AMD capture] stopped the tool an earlier session left running (process {})", pid);
				}
				CloseHandle(process);
			}
		}

		/** @brief Deletes all but the newest session folders, so this one makes kKeptSessions. Returns the newest left, or empty. */
		std::filesystem::path PruneSessions(const std::filesystem::path& a_root)
		{
			std::vector<std::filesystem::path> folders;
			std::error_code error;
			for (const auto& entry : std::filesystem::directory_iterator(a_root, error))
				if (entry.is_directory(error))
					folders.push_back(entry.path());
			// The folders are named by their start time, so they sort by it.
			std::sort(folders.begin(), folders.end());
			while (folders.size() >= kKeptSessions) {
				std::filesystem::remove_all(folders.front(), error);
				folders.erase(folders.begin());
			}
			return folders.empty() ? std::filesystem::path{} : folders.back();
		}

		bool Contains(std::string_view a_text, std::string_view a_part) { return a_text.find(a_part) != std::string_view::npos; }

		/** @brief The text after a_key in a_line, trimmed; nullopt when a_line does not hold a_key. */
		std::optional<std::string> After(std::string_view a_line, std::string_view a_key)
		{
			const auto at = a_line.find(a_key);
			if (at == std::string_view::npos)
				return std::nullopt;
			auto rest = a_line.substr(at + a_key.size());
			while (!rest.empty() && (rest.back() == ' ' || rest.back() == '\r'))
				rest.remove_suffix(1);
			while (!rest.empty() && rest.front() == ' ')
				rest.remove_prefix(1);
			return std::string(rest);
		}

		std::filesystem::path FromUtf8(const std::string& a_text) { return std::filesystem::path(std::u8string(a_text.begin(), a_text.end())); }

		/** @brief Reads one line of the tool's output into the state. Lock held. */
		void OnLine(Tool& a_tool, std::string_view a_line)
		{
			// The tool buffers its later lines until a process connects. Its capture API's line is the first it flushes, and it
			// listens from then on.
			if (Contains(a_line, "Capture API initialized successfully") || Contains(a_line, "Waiting for GPU application to connect") ||
				Contains(a_line, "Monitoring for GPU crashes")) {
				if (a_tool.state == State::Starting)
					a_tool.state = State::Listening;
			} else if (const auto name = After(a_line, "Connecting to process: ")) {
				// The tool prints "[Status] Disconnected" while it connects, and a reconnection prints no "Process connected"
				// line, so its connecting line is the one that names the process. A device created later (another API's)
				// connects again.
				if (a_tool.state == State::Connected && a_tool.detail != *name)
					a_tool.detail += ", then " + *name;
				else
					a_tool.detail = *name;
				a_tool.state = State::Connected;
				++a_tool.connections;
			} else if (const auto saved = After(a_line, "Trace saved to: ")) {
				// The tool writes every capture to the one -o path, so the next capture would overwrite this one: number it now.
				const auto path = FromUtf8(*saved);
				auto numbered = path;
				numbered.replace_filename(fmt::format("{}-{}{}", path.stem().string(), a_tool.results.size() + 1, path.extension().string()));
				std::error_code error;
				std::filesystem::rename(path, numbered, error);
				a_tool.results.push_back({ error ? path : numbered, std::string(a_line) });
			} else if (Contains(a_line, "Memory trace is not actively tracing")) {
				// A memory trace runs from the device's creation to its one dump. A second dump needs a new launch.
				a_tool.results.push_back({ {}, "the memory trace was already written this launch (one per launch): " + std::string(a_line) });
			} else if (Contains(a_line, "Failed to initialize capture API") || Contains(a_line, "Failed to get capture API function table") ||
					   Contains(a_line, "Failed to initialize capture context")) {
				a_tool.state = State::StartFailed;
				a_tool.detail = std::string(a_line);
			} else if (Contains(a_line, "Failed to trigger capture") || Contains(a_line, "Failed to write trace file") || Contains(a_line, "Capture failed") ||
					   Contains(a_line, "trace failed with result") || Contains(a_line, "Feature is not ready for capture") ||
					   Contains(a_line, "A capture is already in progress")) {
				a_tool.results.push_back({ {}, std::string(a_line) });
			}
		}

		/** @brief Reads the tool's output until it exits: into cli.log, the kept tail, and the state. Its own thread. */
		void ReadOutput()
		{
			auto& tool = Get();
			std::ofstream log(tool.dir / "cli.log", std::ios::binary);
			std::string pending;
			char buffer[4096];
			DWORD read = 0;
			while (ReadFile(tool.outputPipe, buffer, sizeof(buffer), &read, nullptr) && read) {
				log.write(buffer, read);
				log.flush();
				pending.append(buffer, read);
				std::lock_guard lock(tool.mutex);
				tool.output.append(buffer, read);
				if (tool.output.size() > 2 * kOutputKept)
					tool.output.erase(0, tool.output.size() - kOutputKept);
				for (auto end = pending.find('\n'); end != std::string::npos; end = pending.find('\n')) {
					OnLine(tool, std::string_view(pending).substr(0, end));
					pending.erase(0, end + 1);
				}
				// A prompt waits for input without a line end.
				if (Contains(pending, "Waiting for GPU application to connect"))
					OnLine(tool, pending);
				tool.changed.notify_all();
			}
			// The pipe closed: the tool exited.
			WaitForSingleObject(tool.process, 5000);
			DWORD code = 0;
			GetExitCodeProcess(tool.process, &code);
			{
				std::lock_guard lock(tool.mutex);
				if (!pending.empty())
					OnLine(tool, pending);
				tool.exitCode = code;
				if (tool.state != State::StartFailed)
					tool.state = State::Exited;
			}
			tool.changed.notify_all();
			logger::info("[AMD capture] the tool exited with code {}", code);
		}

		bool Send(std::string_view a_command)
		{
			auto& tool = Get();
			std::lock_guard lock(tool.writeMutex);
			if (!tool.input)
				return false;
			const std::string line = std::string(a_command) + '\n';
			DWORD written = 0;
			const bool ok = WriteFile(tool.input, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) && written == line.size();
			logger::info("[AMD capture] sent '{}'{}", a_command, ok ? "" : fmt::format(" but the write failed (error {})", GetLastError()));
			return ok;
		}

		/** @brief Sends the capture command for capture a_id once. */
		void RequestCapture(std::uint32_t a_id)
		{
			auto& tool = Get();
			{
				std::lock_guard lock(tool.mutex);
				if (tool.captureId != a_id || tool.requested)
					return;
				tool.requested = true;
				tool.resultsBefore = tool.results.size();
			}
			tool.changed.notify_all();
			Send("c");
		}

		/**
		 * @brief The game exits: quits the tool, and stops it if it does not quit. In profile and memory mode the job stops it
		 * anyway when the game ends without this. Takes no lock: at exit, a thread that held one may have been ended.
		 */
		void Shutdown()
		{
			auto& tool = Get();
			if (!tool.process)
				return;
			if (tool.input) {
				DWORD written = 0;
				WriteFile(tool.input, "q\n", 2, &written, nullptr);
			}
			if (WaitForSingleObject(tool.process, kQuitTimeoutMs) != WAIT_OBJECT_0)
				TerminateProcess(tool.process, 0);
			if (tool.job)
				CloseHandle(tool.job);
		}

		/** @brief Starts the tool with its stdin and stdout piped and its window hidden. Sets the state. */
		bool StartTool(Tool& a_tool, const std::filesystem::path& a_exe, const std::wstring& a_arguments, bool a_killWithGame)
		{
			const auto fail = [&](std::string a_why) {
				std::lock_guard lock(a_tool.mutex);
				a_tool.state = State::StartFailed;
				a_tool.detail = std::move(a_why);
				return false;
			};
			SECURITY_ATTRIBUTES inherit{ sizeof(inherit), nullptr, TRUE };
			HANDLE outRead = nullptr, outWrite = nullptr, inRead = nullptr, inWrite = nullptr;
			if (!CreatePipe(&outRead, &outWrite, &inherit, 1u << 16))
				return fail(fmt::format("its output pipe could not be made (error {})", GetLastError()));
			if (!CreatePipe(&inRead, &inWrite, &inherit, 0)) {
				CloseHandle(outRead);
				CloseHandle(outWrite);
				return fail(fmt::format("its input pipe could not be made (error {})", GetLastError()));
			}
			// The game's ends stay in the game.
			SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
			SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);

			// Only the tool's two pipe ends are inherited, not every inheritable handle the game has.
			SIZE_T size = 0;
			InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
			std::vector<std::byte> attributes(size);
			auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
			HANDLE handles[] = { inRead, outWrite };
			const bool listed = InitializeProcThreadAttributeList(list, 1, 0, &size) &&
			                    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr);

			STARTUPINFOEXW startup{};
			startup.StartupInfo.cb = sizeof(startup);
			startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
			startup.StartupInfo.hStdInput = inRead;
			startup.StartupInfo.hStdOutput = outWrite;
			startup.StartupInfo.hStdError = outWrite;
			startup.lpAttributeList = listed ? list : nullptr;
			std::wstring command = L"\"" + a_exe.wstring() + L"\" " + a_arguments;
			PROCESS_INFORMATION process{};
			const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | (listed ? EXTENDED_STARTUPINFO_PRESENT : 0);
			const bool started = CreateProcessW(a_exe.c_str(), command.data(), nullptr, nullptr, TRUE, flags, nullptr, a_tool.dir.c_str(),
				&startup.StartupInfo, &process);
			const DWORD startError = GetLastError();
			if (listed)
				DeleteProcThreadAttributeList(list);
			CloseHandle(inRead);
			CloseHandle(outWrite);
			if (!started) {
				CloseHandle(outRead);
				CloseHandle(inWrite);
				return fail(fmt::format("CreateProcess failed (error {})", startError));
			}
			// Profile and memory mode: the tool ends with the game, however the game ends. Crash mode: it outlives a crash to
			// finish the dump.
			if (a_killWithGame) {
				a_tool.job = CreateJobObjectW(nullptr, nullptr);
				JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
				limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
				if (!a_tool.job || !SetInformationJobObject(a_tool.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
					!AssignProcessToJobObject(a_tool.job, process.hProcess))
					logger::warn("[AMD capture] the tool is not in a job (error {}): it ends at the game's normal exit only", GetLastError());
			}
			ResumeThread(process.hThread);
			CloseHandle(process.hThread);
			a_tool.process = process.hProcess;
			a_tool.input = inWrite;
			a_tool.outputPipe = outRead;

			FILETIME created{}, exited{}, kernel{}, user{};
			if (GetProcessTimes(process.hProcess, &created, &exited, &kernel, &user)) {
				json info = { { "pid", process.dwProcessId }, { "created", Ticks(created) } };
				Util::FileHelpers::WriteJsonAtomically(a_tool.dir / "cli.json", info, 1, "AMD GPU capture tool");
			}
			std::thread(&ReadOutput).detach();
			return true;
		}

		/** @brief Copies a_from into a_to (made when missing), or names it in the manifest when it is too large for the zip. Worker. */
		void AddFile(Capture::Writer& a_writer, const std::filesystem::path& a_from, const std::filesystem::path& a_to, const std::string& a_section)
		{
			std::error_code error;
			const auto size = std::filesystem::file_size(a_from, error);
			if (error) {
				a_writer.Note(a_section, fmt::format("failed: {}", error.message()));
				return;
			}
			if (size > kZipLimit) {
				a_writer.Note(a_section, fmt::format("left out of the zip ({} MB, over {} MB): it is at {}", size >> 20, kZipLimit >> 20, Util::PathHelpers::ToUtf8(a_from)));
				return;
			}
			std::filesystem::create_directories(a_to, error);
			std::filesystem::copy_file(a_from, a_to / a_from.filename(), std::filesystem::copy_options::overwrite_existing, error);
			a_writer.Note(a_section, error ? fmt::format("failed: {}", error.message()) : fmt::format("ok, {:.1f} MB", size / 1048576.0));
		}

		/** @brief a_path when it exists, else the newest file with extension a_extension in a_dir (the path printed may not convert). */
		std::filesystem::path Resolve(const std::filesystem::path& a_path, const std::filesystem::path& a_dir, std::wstring_view a_extension)
		{
			std::error_code error;
			if (!a_path.empty() && std::filesystem::exists(a_path, error))
				return a_path;
			std::filesystem::path newest;
			std::filesystem::file_time_type newestTime{};
			for (const auto& entry : std::filesystem::directory_iterator(a_dir, error)) {
				if (!entry.is_regular_file(error) || _wcsicmp(entry.path().extension().c_str(), a_extension.data()) != 0)
					continue;
				const auto time = entry.last_write_time(error);
				if (newest.empty() || time > newestTime) {
					newest = entry.path();
					newestTime = time;
				}
			}
			return newest;
		}

		/** @brief Adds a_from's crash dumps and their summaries under amd/a_label. Returns how many. Worker. */
		std::size_t AddCrashFiles(Capture::Writer& a_writer, const std::filesystem::path& a_from, std::string_view a_label)
		{
			if (a_from.empty())
				return 0;
			std::size_t added = 0;
			std::error_code error;
			for (const auto& entry : std::filesystem::directory_iterator(a_from, error)) {
				if (!entry.is_regular_file(error))
					continue;
				const auto name = entry.path().filename().wstring();
				const auto extension = entry.path().extension().wstring();
				if (_wcsnicmp(name.c_str(), L"cli.", 4) == 0)
					continue;
				if (_wcsicmp(extension.c_str(), L".rgd") != 0 && _wcsicmp(extension.c_str(), L".txt") != 0 && _wcsicmp(extension.c_str(), L".json") != 0)
					continue;
				AddFile(a_writer, entry.path(), a_writer.Folder() / "amd" / a_label, fmt::format("amd/{}/{}", a_label, Util::PathHelpers::ToUtf8(entry.path().filename())));
				++added;
			}
			return added;
		}
	}

	void Launch()
	{
		bool fromSwitch = false;
		g_session = ReadSetting(fromSwitch);
		g_selected = g_session;
		if (g_session == Mode::Off)
			return;
		auto& tool = Get();
		const auto setState = [&](State a_state, std::string a_detail = {}) {
			std::lock_guard lock(tool.mutex);
			tool.state = a_state;
			tool.detail = std::move(a_detail);
		};
		logger::info("[AMD capture] {} (set by {})", Key(g_session), fromSwitch ? "CS_AMD_GPU_CAPTURE" : "the menu");
		if (DisplayVendor() == Vendor::Other) {
			setState(State::NotAmd);
			logger::info("[AMD capture] no AMD display adapter: the tool is not started");
			return;
		}
		// It would never connect, and packaging would wait minutes for its reply.
		if (GraphicsAPI::BootMode() == GraphicsAPI::Mode::D3D11) {
			setState(State::NoD3D11);
			logger::info("[AMD capture] System Direct3D 11: the tool cannot capture it and is not started");
			return;
		}
		const auto runtime = DxvkLoader::GetRuntimeDir();
		const auto toolDir = runtime.empty() ? std::filesystem::path{} : runtime / kToolFolder;
		const auto exe = toolDir / kToolExe;
		std::error_code error;
		if (toolDir.empty() || !std::filesystem::exists(exe, error)) {
			setState(State::NotFound);
			logger::warn("[AMD capture] {} is missing: the tool is not started", Util::PathHelpers::ToUtf8(exe));
			return;
		}
		const auto logDir = logger::log_directory();
		if (!logDir) {
			setState(State::StartFailed, "no log folder");
			return;
		}
		const auto root = *logDir / "AmdGpuCapture";
		StopLeftovers(root);
		const auto previous = PruneSessions(root);
		const auto dir = root / Stamp();
		std::filesystem::create_directories(dir, error);
		if (error) {
			setState(State::StartFailed, fmt::format("could not create {}: {}", Util::PathHelpers::ToUtf8(dir), error.message()));
			logger::error("[AMD capture] could not create {}: {}", Util::PathHelpers::ToUtf8(dir), error.message());
			return;
		}
		{
			std::lock_guard lock(tool.mutex);
			tool.dir = dir;
			tool.previousDir = previous;
			tool.state = State::Starting;
		}

		const bool d3d12 = GraphicsAPI::BootMode() == GraphicsAPI::Mode::NativeD3D12;
		if (IsProfile(g_session)) {
			// Each pipeline's driver statistics (registers, spills) in the log, under DCLF's pipeline names (pipelines.csv), so the
			// profile's shaders can be read against them. Set before the device is made, which enables the driver's support.
			if (!::Switches::IsSet("DXVK_PIPELINE_STATS"))
				::Switches::Set("DXVK_PIPELINE_STATS", "1");
			// Pass names in the profile. Native Vulkan: debug labels without the validation layer. DXVK: its Capture debug flag
			// forwards D3D11 annotations (CS's perf events among them) as debug labels; hang and markers include it.
			::Switches::Set("CS_ORG_NATIVE_DEBUG_LABELS", "1");
			if (!::Switches::IsSet("DXVK_DEBUG"))
				::Switches::Set("DXVK_DEBUG", "capture");
			else if (::Switches::Equals("DXVK_DEBUG", "validation"))
				logger::warn("[AMD capture] DXVK_DEBUG=validation forwards no annotations: the profile has no D3D11 pass names");
			if (d3d12)
				logger::info("[AMD capture] native D3D12: the profile has no pass names (RGP reads AMD's marker extension, not D3D12 events)");
		}

		// The process to connect to: this game's executable name.
		wchar_t self[MAX_PATH]{};
		GetModuleFileNameW(nullptr, self, MAX_PATH);
		const auto processName = std::filesystem::path(self).stem().wstring();
		std::wstring arguments;
		const auto quoted = [](const std::filesystem::path& a_path) { return L"\"" + a_path.wstring() + L"\""; };
		switch (g_session) {
		case Mode::Profile:
			// No instruction tracing: it multiplies the profile's size and the capture's stall.
			arguments = L"-m profiling -o " + quoted(dir / L"profile.rgp");
			break;
		case Mode::ProfileTraced:
			// Instruction tracing: each shader's time per instruction. The larger trace buffer keeps a busy frame's waves from
			// overflowing it.
			arguments = L"-m profiling --rgp-instruction-tracing --rgp-sqtt-buffer-size high -o " + quoted(dir / L"profile.rgp");
			break;
		case Mode::Memory:
			arguments = L"-m memory -o " + quoted(dir / L"memory.rmv");
			break;
		default:
			// rgd.exe beside the tool writes the summaries. Enhanced crash analysis is left off on native D3D12, where a crash
			// capture once locked the whole machine on an RX 6600.
			arguments = L"-m crash -o " + quoted(dir / L"crash.rgd") + L" --rgd-text-summary --rgd-json-summary --rgd-expand-markers --rgd-cli-path " +
			            quoted(toolDir) + (d3d12 ? L"" : L" --rgd-enhanced");
			break;
		}
		arguments += L" -p \"" + processName + L"\"";
		logger::info("[AMD capture] starting {} {}", Util::PathHelpers::ToUtf8(exe), Util::PathHelpers::ToUtf8(std::filesystem::path(arguments)));
		if (!StartTool(tool, exe, arguments, g_session != Mode::Crash)) {
			std::lock_guard lock(tool.mutex);
			logger::error("[AMD capture] the tool did not start: {}", tool.detail);
			return;
		}
		std::atexit(&Shutdown);
		// The driver connects when the game creates its device, which follows: wait until the tool listens.
		std::unique_lock lock(tool.mutex);
		if (!tool.changed.wait_for(lock, kReadyTimeout, [&] { return tool.state != State::Starting; }))
			logger::warn("[AMD capture] the tool did not say it was listening within {} s; the game goes on", kReadyTimeout.count());
		else
			logger::info("[AMD capture] the tool is {}; its files go to {}", StateText(tool.state, tool.detail, tool.exitCode), Util::PathHelpers::ToUtf8(dir));
	}

	namespace
	{
		/** @brief amd/: marks the window for a memory trace, takes the profile in its middle, and adds the tool's files. */
		class Section final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				half = false;
				middle = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<std::int64_t>(a_context.Seconds() * 500.0f));
				if (g_session == Mode::Off || g_session == Mode::Crash)
					return;
				Tell(a_context, [](std::uint32_t a_id) {
					auto& tool = Get();
					{
						std::lock_guard lock(tool.mutex);
						if (tool.state != State::Starting && tool.state != State::Listening && tool.state != State::Connected)
							return;
						tool.captureId = a_id;
						tool.requested = false;
					}
					if (g_session == Mode::Memory)
						Send("s dclf-capture-start");
				});
			}

			void Sample(Capture::Context& a_context) override
			{
				if (!IsProfile(g_session) || half || std::chrono::steady_clock::now() < middle)
					return;
				half = true;
				Tell(a_context, &RequestCapture);
			}

			void End(Capture::Context& a_context) override
			{
				if (g_session == Mode::Off || g_session == Mode::Crash)
					return;
				// The memory trace is written now. RequestCapture does nothing when the profile was taken.
				Tell(a_context, [](std::uint32_t a_id) {
					{
						auto& tool = Get();
						std::lock_guard lock(tool.mutex);
						if (tool.captureId != a_id)
							return;
					}
					if (g_session == Mode::Memory)
						Send("s dclf-capture-end");
					RequestCapture(a_id);
				});
			}

			void Write(Capture::Writer& a_writer) override
			{
				if (g_session == Mode::Off) {
					a_writer.Note("amd", "skipped: the AMD GPU capture setting is off");
					return;
				}
				auto& tool = Get();
				std::optional<Result> result;
				bool requested = false;
				std::filesystem::path dir, previousDir;
				{
					std::unique_lock lock(tool.mutex);
					requested = tool.captureId == a_writer.Id() && tool.requested;
					// The tool's reply: the file it saved, or why not.
					if (requested)
						tool.changed.wait_for(lock, kResultTimeout, [&] { return tool.results.size() > tool.resultsBefore || tool.state == State::Exited; });
					if (requested && tool.results.size() > tool.resultsBefore)
						result = tool.results[tool.resultsBefore];
					a_writer.Note("amd", fmt::format("{} mode; the tool is {}", Key(g_session), StateText(tool.state, tool.detail, tool.exitCode)));
					dir = tool.dir;
					previousDir = tool.previousDir;
				}
				if (dir.empty())
					return;
				const auto out = a_writer.Folder() / "amd";
				if (g_session == Mode::Crash) {
					const auto added = AddCrashFiles(a_writer, dir, "this-session") + AddCrashFiles(a_writer, previousDir, "previous-session");
					if (!added)
						a_writer.Note("amd/crash", "ok: no crash dumps in this session or the one before");
				} else {
					const auto section = IsProfile(g_session) ? std::string("amd/profile.rgp") : std::string("amd/memory.rmv");
					const wchar_t* extension = IsProfile(g_session) ? L".rgp" : L".rmv";
					if (!requested)
						a_writer.Note(section, "skipped: the tool was not running when the window started");
					else if (!result) {
						// No reply: the newest file of the kind may still be this capture's.
						if (const auto file = Resolve({}, dir, extension); !file.empty())
							AddFile(a_writer, file, out, section + " (unconfirmed: the tool did not say it saved it)");
						else
							a_writer.Note(section, "failed: the tool did not answer the capture command in time, or exited");
					} else if (result->path.empty())
						a_writer.Note(section, "failed: " + result->line);
					else if (const auto file = Resolve(result->path, dir, extension); !file.empty())
						AddFile(a_writer, file, out, section);
					else
						a_writer.Note(section, "failed: the tool said it saved the file, but it is not there: " + result->line);
				}
				std::string output;
				{
					std::lock_guard lock(tool.mutex);
					output = tool.output;
				}
				a_writer.Text("amd/cli.log", std::move(output));
			}

		private:
			/** @brief Talks to the tool on a worker: its input is a pipe. */
			static void Tell(Capture::Context& a_context, std::function<void(std::uint32_t)> a_talk)
			{
				a_context.RunOn(Capture::Thread::Worker, "amd", [id = a_context.Id(), talk = std::move(a_talk)](Capture::Answer&) { talk(id); });
			}

			bool half = false;
			std::chrono::steady_clock::time_point middle;
		};
	}

	void Register() { Capture::Register({ .name = "amd" }, std::make_unique<Section>()); }

	void DrawControls()
	{
		// Players without an AMD card never see it, unless it is already on, so it can be turned off.
		static const Vendor vendor = DisplayVendor();
		if (vendor == Vendor::Other && g_selected == Mode::Off && g_session == Mode::Off)
			return;
		const std::array<const char*, static_cast<std::size_t>(Mode::Count)> labels = {
			T(TKEY("mode_off"), "Off"),
			T(TKEY("mode_profile"), "Profile (RGP)"),
			T(TKEY("mode_memory"), "Memory trace (RMV)"),
			T(TKEY("mode_crash"), "Crash dump (RGD)"),
			T(TKEY("mode_profile_traced"), "Profile with instruction tracing (RGP)"),
		};
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(T(TKEY("label"), "AMD GPU capture"));
		ImGui::SameLine();
		ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
		int index = static_cast<int>(g_selected);
		if (ImGui::Combo("##AmdGpuCapture", &index, labels.data(), static_cast<int>(labels.size())) && index != static_cast<int>(g_selected)) {
			g_selected = static_cast<Mode>(index);
			SaveSetting(g_selected);
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("tooltip"),
				"Runs AMD's Radeon Developer Panel tool beside the game, for AMD graphics cards only, and adds its file to the diagnostic "
				"capture. Applies at the next launch.\n"
				"Profile: an RGP profile of one frame in the middle of the capture, with each pass named. The game stops for a moment while "
				"it is taken, and the zip grows by about 100 MB.\n"
				"Memory trace: an RMV trace of every GPU allocation since the game started, written at the capture's end. It can be "
				"hundreds of MB.\n"
				"Crash dump: an RGD dump and its summaries when the GPU crashes or hangs. The GPU runs somewhat slower with it on.\n"
				"Profile with instruction tracing: the profile, plus the time each shader spends on each instruction. The game stops for "
				"longer while it is taken, and the file is several times larger; past 512 MB it stays in the tool's folder and the capture "
				"names it.\n"
				"Both profiles also log each pipeline's register use and spills."));
		const auto& theme = Menu::GetSingleton()->GetTheme();
		if (g_selected != g_session)
			ImGui::TextColored(theme.StatusPalette.RestartNeeded, "%s", T(TKEY("next_launch"), "The AMD GPU capture changes at the next launch."));
		if (g_session == Mode::Off)
			return;
		auto& tool = Get();
		State state;
		std::string detail;
		std::uint32_t exitCode = 0;
		{
			std::lock_guard lock(tool.mutex);
			state = tool.state;
			detail = tool.detail;
			exitCode = tool.exitCode;
		}
		const auto* i18n = I18n::GetSingleton();
		std::string text;
		switch (state) {
		case State::NotAmd:
			text = T(TKEY("status_not_amd"), "Capture tool: not started, no AMD graphics card was found.");
			break;
		case State::NoD3D11:
			text = T(TKEY("status_no_d3d11"), "Capture tool: not started, it cannot capture System Direct3D 11.");
			break;
		case State::NotFound:
			text = T(TKEY("status_not_found"), "Capture tool: not found in CommunityShaders/bin/RadeonDeveloperPanel. Reinstall Community Shaders.");
			break;
		case State::StartFailed:
			text = i18n->Format(TKEY("status_failed"), { { "reason", detail } }, "Capture tool: did not start ({reason}).");
			break;
		case State::Starting:
			text = T(TKEY("status_starting"), "Capture tool: running, but it has not said it is ready.");
			break;
		case State::Listening:
			text = T(TKEY("status_listening"), "Capture tool: running, but the game's graphics device has not connected.");
			break;
		case State::Connected:
			text = i18n->Format(TKEY("status_connected"), { { "process", detail } }, "Capture tool: running, connected to {process}.");
			break;
		case State::Exited:
			text = i18n->Format(TKEY("status_exited"), { { "code", std::to_string(exitCode) } }, "Capture tool: exited (code {code}).");
			break;
		default:
			break;
		}
		const bool working = state == State::Listening || state == State::Connected || state == State::Starting;
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(working ? theme.StatusPalette.InfoColor : theme.StatusPalette.Warning, "%s", text.c_str());
		ImGui::PopTextWrapPos();
	}
}

#undef I18N_KEY_PREFIX
