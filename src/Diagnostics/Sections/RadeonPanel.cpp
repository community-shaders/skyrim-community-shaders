// The tool's output is not a documented format: after an update of it, check the lines matched in OnLine, or a finished capture is not
// noticed and the section ends only at its time limit.

#include "RadeonPanel.h"

#include "SectionsInternal.h"

#include "Diagnostics/Capture/Section.h"
#include "GameExit.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "RenderGraph/Mode.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Modules.h"
#include "Utils/Switches.h"
#include "Utils/UI.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdlib>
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
		// A profile with instruction tracing takes a while to write.
		constexpr auto kResultTimeout = std::chrono::minutes(3);
		constexpr DWORD kQuitTimeoutMs = 3000;
		// A larger file stays where the tool wrote it, and the manifest names it.
		constexpr std::uintmax_t kZipLimit = 512ull << 20;
		// Session folders kept, this one included. Traced profiles are large.
		constexpr std::size_t kKeptSessions = 4;
		constexpr const wchar_t* kToolFolder = L"RadeonDeveloperPanel";
		constexpr const wchar_t* kToolExe = L"RadeonDeveloperPanelCLI.exe";
		constexpr const wchar_t* kProfile = L"profile.rgp";

		enum class State : std::uint8_t
		{
			Off,
			NotAmd,       // no AMD display adapter
			NotFound,     // the tool is not installed
			StartFailed,  // or it could not start its capture API
			Starting,     // no ready line yet
			Listening,    // the game's device has not connected. In crash mode the tool says so only at a crash
			Connected,
			Exited,
		};

		struct Tool
		{
			std::mutex mutex;
			std::condition_variable changed;
			State state = State::Off;
			std::string detail;         // the connected process, why it failed, or its exit code
			std::filesystem::path dir;  // this session's folder
			// The capture whose profile is awaited: its id, whether the request went out, and the tool's reply. Empty: the profile is saved.
			std::uint32_t captureId = 0;
			bool requested = false;
			std::optional<std::string> reply;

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
			constexpr std::array kKeys{ "off", "profile", "crash", "profile-traced" };
			static_assert(kKeys.size() == static_cast<std::size_t>(Mode::Count));
			return kKeys[static_cast<std::size_t>(a_mode)];
		}

		/** @brief Ignores case and surrounding whitespace. */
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

		/** @brief CS_AMD_GPU_CAPTURE when set, else the menu's choice, else Off. */
		Mode ReadSetting(bool& a_fromSwitch)
		{
			a_fromSwitch = false;
			if (const auto value = ::Switches::Find("CS_AMD_GPU_CAPTURE")) {
				if (const auto mode = FromKey(*value)) {
					a_fromSwitch = true;
					return *mode;
				}
				logger::warn("[AMD capture] CS_AMD_GPU_CAPTURE={} is not off, profile, profile-traced or crash; ignored", *value);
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
			logger::warn("[AMD capture] {}: Mode {} is not off, profile, profile-traced or crash; the capture is off", Util::PathHelpers::ToUtf8(path), found->get<std::string>());
			return Mode::Off;
		}

		void SaveSetting(Mode a_mode)
		{
			json settings = json::object();
			settings["Mode"] = Key(a_mode);
			if (Util::FileHelpers::WriteJsonAtomically(SettingPath(), settings, 1, "AMD GPU capture"))
				logger::info("[AMD capture] {} saved for the next launch", Key(a_mode));
		}

		/** @brief In English, for the log and the manifest. */
		std::string StateText(const Tool& a_tool)
		{
			return fmt::format("{}{}{}", magic_enum::enum_name(a_tool.state), a_tool.detail.empty() ? "" : ": ", a_tool.detail);
		}

		enum class Vendor : std::uint8_t
		{
			Amd,
			Other,
			Unknown,
		};

		/** @brief From the display devices, so that no graphics API is touched. */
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

		std::uint64_t Ticks(FILETIME a_time) { return (static_cast<std::uint64_t>(a_time.dwHighDateTime) << 32) | a_time.dwLowDateTime; }

		/** @brief Stops a tool that an earlier session left running in crash mode. It would connect to this game before this session's does. */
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
				// Windows reuses ids, so the start time tells the tool from a later process.
				if (GetProcessTimes(process, &start, &exited, &kernel, &user) && Ticks(start) == created && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
					TerminateProcess(process, 0);
					WaitForSingleObject(process, kQuitTimeoutMs);
					logger::info("[AMD capture] stopped the tool an earlier session left running (process {})", pid);
				}
				CloseHandle(process);
			}
		}

		/** @brief Makes room for this session among kKeptSessions folders. */
		void PruneSessions(const std::filesystem::path& a_root)
		{
			std::vector<std::filesystem::path> folders;
			std::error_code error;
			for (const auto& entry : std::filesystem::directory_iterator(a_root, error))
				if (entry.is_directory(error))
					folders.push_back(entry.path());
			// They are named by their start time.
			std::sort(folders.begin(), folders.end());
			while (folders.size() >= kKeptSessions) {
				std::filesystem::remove_all(folders.front(), error);
				folders.erase(folders.begin());
			}
		}

		/** @brief The text after a_key in a_line, trimmed. */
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

		/** @brief Lock held. */
		void OnLine(Tool& a_tool, std::string_view a_line)
		{
			// The tool buffers its later lines until a process connects. The first of these that it flushes means it listens.
			if (a_line.contains("Capture API initialized successfully") || a_line.contains("Waiting for GPU application to connect") ||
				a_line.contains("Monitoring for GPU crashes")) {
				if (a_tool.state == State::Starting)
					a_tool.state = State::Listening;
			} else if (const auto name = After(a_line, "Connecting to process: ")) {
				// The one line that names the process at a reconnection too. A device created later (another API's) connects again.
				if (a_tool.state == State::Connected && a_tool.detail != *name)
					a_tool.detail += ", then " + *name;
				else
					a_tool.detail = *name;
				a_tool.state = State::Connected;
			} else if (a_line.contains("Trace saved to: ")) {
				if (!a_tool.reply)
					a_tool.reply.emplace();
			} else if (a_line.contains("Failed to initialize capture API") || a_line.contains("Failed to get capture API function table") ||
					   a_line.contains("Failed to initialize capture context")) {
				a_tool.state = State::StartFailed;
				a_tool.detail = std::string(a_line);
			} else if (a_line.contains("Failed to trigger capture") || a_line.contains("Failed to write trace file") || a_line.contains("Capture failed") ||
					   a_line.contains("trace failed with result") || a_line.contains("Feature is not ready for capture") ||
					   a_line.contains("A capture is already in progress")) {
				if (!a_tool.reply)
					a_tool.reply.emplace(a_line);
			}
		}

		/** @brief Reads the tool's output until it exits. A thread of its own: it blocks in a pipe read for the session. */
		void ReadOutput()
		{
			SetThreadDescription(GetCurrentThread(), L"CS AMD capture tool output");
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
				for (auto end = pending.find('\n'); end != std::string::npos; end = pending.find('\n')) {
					OnLine(tool, std::string_view(pending).substr(0, end));
					pending.erase(0, end + 1);
				}
				// A prompt waits for input without a line end.
				if (pending.contains("Waiting for GPU application to connect"))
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
				if (tool.state != State::StartFailed) {
					tool.state = State::Exited;
					tool.detail = std::to_string(code);
				}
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

		void RequestCapture(std::uint32_t a_id)
		{
			auto& tool = Get();
			{
				std::lock_guard lock(tool.mutex);
				if (tool.captureId != a_id || tool.requested)
					return;
				tool.requested = true;
				tool.reply.reset();
				// Of a capture that did not wait for it.
				std::error_code error;
				std::filesystem::remove(tool.dir / kProfile, error);
			}
			Send("c");
		}

		/** @brief The game exits. Takes no lock: a thread that held one may have been ended. */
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
			SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
			SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);

			// The tool inherits only its two pipe ends, not every inheritable handle the game has.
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
			// Ends the tool however the game ends. In crash mode it outlives the game to finish the dump.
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

	}

	void Launch()
	{
		bool fromSwitch = false;
		g_session = ReadSetting(fromSwitch);
		g_selected = g_session;
		const auto logDir = logger::log_directory();
		// Also with the capture off: a tool left running would connect to this game.
		if (logDir)
			StopLeftovers(*logDir / kFolder);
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
		const auto runtime = Util::PathHelpers::GetRuntimeDir();
		const auto toolDir = runtime.empty() ? std::filesystem::path{} : runtime / kToolFolder;
		const auto exe = toolDir / kToolExe;
		std::error_code error;
		if (toolDir.empty() || !std::filesystem::exists(exe, error)) {
			setState(State::NotFound);
			logger::warn("[AMD capture] {} is missing: the tool is not started", Util::PathHelpers::ToUtf8(exe));
			return;
		}
		if (!logDir) {
			setState(State::StartFailed, "no log folder");
			return;
		}
		const auto root = *logDir / kFolder;
		PruneSessions(root);
		const auto dir = root / Util::FileStamp();
		std::filesystem::create_directories(dir, error);
		if (error) {
			setState(State::StartFailed, fmt::format("could not create {}: {}", Util::PathHelpers::ToUtf8(dir), error.message()));
			logger::error("[AMD capture] could not create {}: {}", Util::PathHelpers::ToUtf8(dir), error.message());
			return;
		}
		{
			std::lock_guard lock(tool.mutex);
			tool.dir = dir;
			tool.state = State::Starting;
		}

		const bool d3d12 = RenderGraph::Mode::NativeD3D12();
		if (IsProfile(g_session)) {
			// Each pipeline's registers and spills in the log, to read the profile's shaders against. The device enables them when it is made.
			if (!::Switches::IsSet("DXVK_PIPELINE_STATS"))
				::Switches::Set("DXVK_PIPELINE_STATS", "1");
			// Pass names in the profile, without the validation layer.
			::Switches::Set("CS_ORG_NATIVE_DEBUG_LABELS", "1");
			if (d3d12)
				logger::info("[AMD capture] native D3D12: the profile has no pass names (RGP reads AMD's marker extension, not D3D12 events)");
		}

		const auto processName = std::filesystem::path(Util::ModulePath(::GetModuleHandleW(nullptr))).stem().wstring();
		std::wstring arguments;
		const auto quoted = [](const std::filesystem::path& a_path) { return L"\"" + a_path.wstring() + L"\""; };
		switch (g_session) {
		case Mode::Profile:
			arguments = L"-m profiling -o " + quoted(dir / kProfile);
			break;
		case Mode::ProfileTraced:
			// The larger trace buffer keeps a busy frame's waves from overflowing it.
			arguments = L"-m profiling --rgp-instruction-tracing --rgp-sqtt-buffer-size high -o " + quoted(dir / kProfile);
			break;
		default:
			// Enhanced crash analysis stays off on native D3D12, where a crash capture can lock the whole machine.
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
		GameExit::OnExit(&Shutdown);
		std::unique_lock lock(tool.mutex);
		if (!tool.changed.wait_for(lock, kReadyTimeout, [&] { return tool.state != State::Starting; }))
			logger::warn("[AMD capture] the tool did not say it was listening within {} s; the game goes on", kReadyTimeout.count());
		else
			logger::info("[AMD capture] the tool is {}; its files go to {}", StateText(tool), Util::PathHelpers::ToUtf8(dir));
	}

	namespace
	{
		class Section final : public Capture::Contributor
		{
		public:
			void Begin(Capture::Context& a_context) override
			{
				half = false;
				middle = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<std::int64_t>(a_context.Seconds() * 500.0f));
				if (!IsProfile(g_session))
					return;
				Tell(a_context, [](std::uint32_t a_id) {
					auto& tool = Get();
					std::lock_guard lock(tool.mutex);
					if (tool.state != State::Starting && tool.state != State::Listening && tool.state != State::Connected)
						return;
					tool.captureId = a_id;
					tool.requested = false;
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
				// RequestCapture does nothing when the profile was taken.
				if (IsProfile(g_session))
					Tell(a_context, &RequestCapture);
			}

			void Write(Capture::Writer& a_writer) override
			{
				if (g_session == Mode::Off) {
					a_writer.Note("amd", "skipped: the AMD GPU capture setting is off");
					return;
				}
				auto& tool = Get();
				bool requested = false;
				std::optional<std::string> reply;
				std::filesystem::path dir;
				{
					std::unique_lock lock(tool.mutex);
					requested = tool.captureId == a_writer.Id() && tool.requested;
					if (requested) {
						// A cancel does not signal the tool's condition, so it is asked about in between.
						const auto until = std::chrono::steady_clock::now() + kResultTimeout;
						while (!tool.reply && tool.state != State::Exited && !a_writer.Cancelled() && std::chrono::steady_clock::now() < until)
							tool.changed.wait_for(lock, std::chrono::milliseconds(250));
						if (a_writer.Cancelled())
							return;
						reply = tool.reply;
					}
					a_writer.Note("amd", fmt::format("{} mode; the tool is {}", Key(g_session), StateText(tool)));
					dir = tool.dir;
				}
				if (dir.empty())
					return;
				if (g_session == Mode::Crash)
					a_writer.Note("amd/crash", "skipped: a dump is offered at the start after the crash (\"Package its logs\")");
				else if (!requested)
					a_writer.Note("amd/profile.rgp", "skipped: the tool was not running when the window started");
				else if (reply && !reply->empty())
					a_writer.Note("amd/profile.rgp", "failed: " + *reply);
				else {
					// The next capture's has the same name.
					const auto kept = dir / fmt::format("profile-{}.rgp", a_writer.Id());
					std::error_code error;
					std::filesystem::rename(dir / kProfile, kept, error);
					if (error)
						a_writer.Note("amd/profile.rgp", reply ? "failed: the tool said it saved the profile, but it is not there: " + error.message() :
																 "failed: the tool did not answer the capture command in time, or exited");
					else
						AddFile(a_writer, kept, a_writer.Folder() / "amd", reply ? "amd/profile.rgp" : "amd/profile.rgp (the tool did not say it saved it)");
				}
				a_writer.Text("amd/cli.log", ReadClipped(dir / "cli.log").value_or(std::string{}));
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
		{
			std::lock_guard lock(tool.mutex);
			state = tool.state;
			detail = tool.detail;
		}
		const auto* i18n = I18n::GetSingleton();
		std::string text;
		switch (state) {
		case State::NotAmd:
			text = T(TKEY("status_not_amd"), "Capture tool: not started, no AMD graphics card was found.");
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
			text = i18n->Format(TKEY("status_exited"), { { "code", detail } }, "Capture tool: exited (code {code}).");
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
