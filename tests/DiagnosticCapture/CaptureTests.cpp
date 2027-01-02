// The capture's core with a small host: a worker whose jobs run when the test says, sections with every fault, and a cancel in every phase.

#include "Capture.h"
#include "Helpers.h"
#include "Section.h"
#include "Session.h"

#include "../DrawcallLimitFixCPU/Check.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>

#include <Windows.h>

using namespace Diagnostics::Capture;
using namespace std::chrono_literals;

namespace
{
	std::filesystem::path root;
	std::deque<std::function<void()>> worker;
	std::uint32_t frame = 0;
	bool menuOpen = false;
	int logCopies = 0;
	std::filesystem::path lastResult;
	std::filesystem::path delivered;  // the last zip given to the player

	void RunWorker()
	{
		while (!worker.empty()) {
			auto job = std::move(worker.front());
			worker.pop_front();
			job();
		}
	}

	void Present(bool a_worker = true)
	{
		++frame;
		OnPresent();
		if (a_worker)
			RunWorker();
		std::this_thread::sleep_for(1ms);
	}

	/** @brief Steps until a_phase, or until the capture is over. */
	bool StepTo(Phase a_phase, bool a_worker = true)
	{
		const auto until = std::chrono::steady_clock::now() + 20s;
		while (CurrentPhase() != a_phase) {
			Present(a_worker);
			if (std::chrono::steady_clock::now() > until || (CurrentPhase() == Phase::Idle && a_phase != Phase::Idle))
				return false;
		}
		return true;
	}

	std::vector<std::string> calls;  // what ran, in order

	struct Behaviour
	{
		std::string throwIn;
		bool never = false;
		bool leak = false;
		bool settlesLate = false;
		int polls = 0;  // Presents a poll before the window takes
	};

	class Tester final : public Contributor
	{
	public:
		Tester(std::string a_name, Behaviour a_behaviour) :
			name(std::move(a_name)), behaviour(std::move(a_behaviour)) {}

		void Begin(Context& a_context) override
		{
			calls.push_back("begin " + name);
			on = true;
			left = behaviour.polls;
			Fault("Begin");
			a_context.RunOn(Thread::Worker, name + " job", [this](Answer& a_answer) {
				Fault("Job");
				a_answer.File(name + "-job.txt", "job");
			});
		}
		bool Poll(Context& a_context) override
		{
			Fault("Poll");
			if (behaviour.never)
				return behaviour.settlesLate && a_context.LastPoll();
			if (left-- > 0)
				return false;
			// A Finish section has no End: it is over once it is done.
			on = on && !a_context.Ended();
			return true;
		}
		void Sample(Context&) override { Fault("Sample"); }
		void End(Context&) override
		{
			calls.push_back("end " + name);
			on = false;
			Fault("End");
		}
		void Cancel() override
		{
			calls.push_back("cancel " + name);
			on = on && behaviour.leak;
		}
		bool Armed() const override { return on; }
		void Write(Writer& a_writer) override
		{
			Fault("Write");
			a_writer.Text(name + ".txt", "xx");
		}

	private:
		void Fault(std::string_view a_call) const
		{
			if (behaviour.throwIn == a_call)
				throw std::runtime_error("fault");
		}
		const std::string name;
		const Behaviour behaviour;
		bool on = false;
		int left = 0;
	};

	/** @brief The sections that throw, by the call they do it in. */
	constexpr std::pair<const char*, const char*> kFaulty[]{ { "bad begin", "Begin" }, { "bad poll", "Poll" }, { "bad sample", "Sample" }, { "bad end", "End" }, { "bad write", "Write" } };

	void Add(std::string a_name, Stage a_stage, Behaviour a_behaviour = {}, int a_order = 0)
	{
		Register({ .name = a_name, .stage = a_stage, .deadline = 200ms, .order = a_order },
			std::make_unique<Tester>(a_name, std::move(a_behaviour)));
	}

	std::string ReadAll(const std::filesystem::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary);
		return { std::istreambuf_iterator<char>(in), {} };
	}

	/** @brief Unzips a_zip with Windows' tar, started in the zip's folder, and returns its files by name inside the capture's folder. */
	std::map<std::string, std::string> Unzip(const std::filesystem::path& a_zip)
	{
		const auto out = root / "unzipped";
		std::filesystem::remove_all(out);
		std::filesystem::create_directories(out);
		wchar_t* windows = nullptr;
		_wdupenv_s(&windows, nullptr, L"SystemRoot");
		const auto command = L"\"\"" + std::wstring(windows ? windows : L"C:\\Windows") + L"\\System32\\tar.exe\" -xf \"" + a_zip.filename().wstring() + L"\" -C \"" + out.filename().wstring() + L"\"\"";
		std::free(windows);
		std::filesystem::current_path(root);
		Check(_wsystem(command.c_str()) == 0, "the zip can be read");
		std::filesystem::current_path(root.parent_path());  // a current folder cannot be removed
		std::map<std::string, std::string> files;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(out))
			if (entry.is_regular_file())
				files[entry.path().lexically_relative(out / a_zip.stem()).generic_string()] = ReadAll(entry.path());
		return files;
	}

	bool StartsWith(const nlohmann::json& a_sections, const std::string& a_name, std::string_view a_state)
	{
		return a_sections.contains(a_name) && a_sections[a_name].get<std::string>().starts_with(a_state);
	}

	std::size_t CaptureFolders()
	{
		std::size_t count = 0;
		for (const auto& entry : std::filesystem::directory_iterator(root))
			count += entry.path().filename().string().starts_with("CS-Capture-");
		return count;
	}

	std::ptrdiff_t CallAt(std::string_view a_call)
	{
		const auto at = std::ranges::find(calls, a_call);
		return at == calls.end() ? -1 : at - calls.begin();
	}

	void TestFaults()
	{
		calls.clear();
		Request(1.0f, true);
		Check(StepTo(Phase::Recording), "the window starts");
		// Contents sections run one at a time, the lower order first, after AsPlayed.
		Check(CallAt("begin played") >= 0 && CallAt("begin played") < CallAt("begin first"), "AsPlayed runs before Contents");
		Check(CallAt("begin first") < CallAt("begin second") && CallAt("begin second") < CallAt("begin good"), "Contents runs in its order, before the window");
		Check(StepTo(Phase::Idle), "the capture ends");
		Check(lastResult.extension() == ".zip", "the zip is written with failing sections in it");
		Check(StillArmed().empty(), "nothing is armed after a capture with failing sections");
		Check(logCopies == 0, "the log copy ended");
		const auto files = Unzip(lastResult);
		const auto manifest = nlohmann::json::parse(files.at("manifest.json"));
		const auto& sections = manifest["sections"];
		for (const auto& [name, call] : kFaulty)
			Check(StartsWith(sections, name, std::format("failed in {}: fault", call)), std::format("a throw in {} is noted", call));
		Check(StartsWith(sections, "bad job job", "failed: fault"), "a throw in a job is noted");
		Check(StartsWith(sections, "never", "timed out"), "a section that never finishes is noted");
		Check(StartsWith(sections, "never priming", "timed out"), "a section that never finishes before the window is noted");
		Check(StartsWith(sections, "late.txt", "ok"), "a section that settles at its deadline is written");
		Check(StartsWith(sections, "good.txt", "ok") && files.at("good.txt") == "xx", "the good section's file is written");
		Check(files.contains("good-job.txt"), "a job's file is written");
		Check(!files.contains("never.txt"), "a dropped section writes nothing");
		Check(files.at("path.txt").find("%USERPROFILE%") != std::string::npos, "the profile path is redacted");
		Check(files.at("ring.txt") == "ring", "the ring's file is written");
		Check(files.contains("start/snap.txt") && files.contains("end/snap.txt"), "the snapshots are written");
		Check(CaptureFolders() == 1, "only the zip is left");
		std::filesystem::remove(lastResult);
	}

	/** @brief Cancels in a_phase. a_lateJobs: the worker is held, so its jobs run after the cancel. */
	void TestCancel(Phase a_phase, const char* a_name, bool a_lateJobs)
	{
		lastResult.clear();
		Request(1.0f, true);
		Check(a_phase == Phase::Armed || StepTo(a_phase, false), std::format("{} comes", a_name));
		Cancel();
		const auto armed = StillArmed();
		Check(armed.empty(), std::format("nothing is armed after a cancel while {} ({} left)", a_name, armed.size()));
		if (!a_lateJobs)
			RunWorker();
		for (int i = 0; i < 3; ++i)
			Present(!a_lateJobs);
		RunWorker();
		Check(StepTo(Phase::Idle), std::format("the cancel while {} ends", a_name));
		RunWorker();
		Check(StillArmed().empty(), std::format("no late job armed anything after the cancel while {}", a_name));
		Check(CaptureFolders() == 0, std::format("the cancel while {} leaves no files", a_name));
		Check(lastResult.empty() && logCopies == 0, std::format("the cancel while {} gives no result and ends the log copy", a_name));
	}

	std::string Encoded(std::wstring_view a_text, UINT a_codePage)
	{
		std::string out(a_text.size() * 4, '\0');
		out.resize(static_cast<std::size_t>(WideCharToMultiByte(a_codePage, 0, a_text.data(), static_cast<int>(a_text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr)));
		return out;
	}

	std::string Utf16(std::wstring_view a_text) { return { reinterpret_cast<const char*>(a_text.data()), a_text.size() * sizeof(wchar_t) }; }

	/** @brief The user's name leaves a text in every way a file can hold its path. The names are invented. */
	void TestRedaction()
	{
		const std::string name = "%USERPROFILE%";
		// Tamsin Oakfern, Zo\u00EB Br\u00FCnhild and Mirela in Cyrillic.
		for (const std::wstring user : { L"Tamsin Oakfern", L"Zo\u00EB Br\u00FCnhild", L"\u041C\u0438\u0440\u0435\u043B\u0430" }) {
			const Redaction redact(std::vector<PrivatePath>{ { L"C:\\Users\\" + user, name } });
			for (const std::wstring slash : { L"\\", L"\\\\", L"\\\\\\\\", L"/", L"\\/" }) {
				const auto path = L"C:" + slash + L"Users" + slash + user;
				const auto text = L"at " + path + slash + L"Documents, " + path + slash + L"AppData";
				const auto clean = L"at %USERPROFILE%" + slash + L"Documents, %USERPROFILE%" + slash + L"AppData";
				for (const UINT codePage : { UINT{ CP_UTF8 }, UINT{ CP_ACP }, UINT{ CP_OEMCP } })
					Check(redact(Encoded(text, codePage)) == Encoded(clean, codePage), std::format("the path is redacted in code page {}", codePage));
				Check(redact(Utf16(text)) == Utf16(clean), "the path is redacted in UTF-16");
				auto upper = text;
				CharUpperBuffW(upper.data(), static_cast<DWORD>(upper.size()));
				Check(redact(Encoded(upper, CP_UTF8)).starts_with("AT %USERPROFILE%"), "the path is redacted in capitals");
			}
			// A JSON writer that keeps to ASCII, and one that does not.
			const nlohmann::json json = Encoded(L"C:\\Users\\" + user + L"\\x", CP_UTF8);
			for (const bool ascii : { false, true })
				Check(redact(json.dump(-1, ' ', ascii)) == "\"%USERPROFILE%\\\\x\"", "the path is redacted in JSON");
			// A JSON text inside another: the letters' escapes get a second slash too.
			const nlohmann::json nested = json.dump(-1, ' ', true);
			Check(redact(nested.dump(-1, ' ', true)) == "\"\\\"%USERPROFILE%\\\\\\\\x\\\"\"", "the path is redacted in JSON inside JSON");
		}
		// Only one of the two letters in capitals.
		const Redaction mixed(std::vector<PrivatePath>{ { L"C:\\Users\\Zo\u00EB Br\u00FCnhild", name } });
		const std::wstring mixedPath = L"c:\\users\\ZO\u00CB br\u00FCnhild\\x";
		for (const UINT codePage : { UINT{ CP_UTF8 }, UINT{ CP_ACP } })
			Check(mixed(Encoded(mixedPath, codePage)) == "%USERPROFILE%\\x", std::format("the path is redacted in mixed case in code page {}", codePage));
		Check(mixed(Utf16(mixedPath)) == Utf16(L"%USERPROFILE%\\x"), "the path is redacted in mixed case in UTF-16");
		Check(mixed("C:\\Users\\Zo C:\\Users\\Zoe") == "C:\\Users\\Zo C:\\Users\\Zoe", "a path that only starts the same is kept");
		const Redaction drive(std::vector<PrivatePath>{ { L"D:\\", "%DOCUMENTS%" }, { L"", name } });
		Check(drive("D:\\Games\\x") == "D:\\Games\\x", "a drive alone and an unknown path redact nothing");
		const Redaction both(std::vector<PrivatePath>{ { L"D:\\Home\\Tamsin\\", "%DOCUMENTS%" }, { L"C:\\Users\\TAMSIN~1", name } });
		Check(both("d:\\home\\tamsin\\a C:\\Users\\Tamsin~1\\b") == "%DOCUMENTS%\\a %USERPROFILE%\\b", "each path has its own name");
	}

	/** @brief Plugins hold editor IDs in a code page. One must not cost its whole file. */
	void TestJsonText()
	{
		Check(JsonText(nlohmann::json("caf\xE9")) == "\"caf\xEF\xBF\xBD\"", "a byte that is no UTF-8 is replaced");
	}

	/** @brief A text file that cannot be read may name the user, so it is not in the zip. */
	void TestUnreadableFile()
	{
		bool whole = false;
		HANDLE held = INVALID_HANDLE_VALUE;
		const auto write = [&](Writer& a_writer) {
			std::ofstream(a_writer.Folder() / "held.txt") << "text";
			held = CreateFileW((a_writer.Folder() / "held.txt").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		};
		Check(PackageFiles("held", write, [&] { whole = true; }), "files with a held one are packaged");
		Check(StepTo(Phase::Idle), "the packaging with a held file ends");
		Check(held != INVALID_HANDLE_VALUE && !lastResult.empty() && lastResult.extension() != ".zip", "a file that cannot be redacted stops the zip");
		Check(!whole, "a zip that failed is not reported as whole");
		CloseHandle(held);
		std::filesystem::remove_all(lastResult);

		// One that can be deleted is left out, and the zip is made without it.
		const auto writeDeletable = [&](Writer& a_writer) {
			std::ofstream(a_writer.Folder() / "held.txt") << "text";
			held = CreateFileW((a_writer.Folder() / "held.txt").c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
		};
		Check(PackageFiles("held", writeDeletable, [&] { whole = true; }), "files with one that can only be deleted are packaged");
		Check(StepTo(Phase::Idle), "the packaging without a file ends");
		Check(held != INVALID_HANDLE_VALUE && lastResult.extension() == ".zip", "a file that is left out does not stop the zip");
		Check(!whole, "a zip that lacks a file is not reported as whole");
		CloseHandle(held);
		std::filesystem::remove(lastResult);
	}

	/** @brief The folder is named after the second. */
	void TestSameSecond()
	{
		std::vector<std::filesystem::path> results;
		for (int i = 0; i < 2; ++i) {
			Check(PackageFiles("same second", [](Writer& a_writer) { a_writer.Text("a.txt", "a"); }, {}), "files are packaged");
			Check(StepTo(Phase::Idle), "the packaging ends");
			Check(lastResult.extension() == ".zip" && !std::ranges::contains(results, lastResult), "each capture has a zip of its own");
			results.push_back(lastResult);
		}
		for (const auto& result : results)
			std::filesystem::remove(result);
	}

	/** @brief A cancel after the zip is whole, before the capture saw that. */
	void TestLateCancel()
	{
		lastResult.clear();
		delivered.clear();
		Request(1.0f, false);
		Check(StepTo(Phase::Packaging), "a capture from the menu is packaged");
		RunWorker();
		Cancel();
		Check(StepTo(Phase::Idle), "the late cancel ends");
		RunWorker();
		Check(CaptureFolders() == 0 && lastResult.empty(), "the late cancel leaves no zip and no result");
		Check(delivered.empty(), "the late cancel gives the player no zip");

		Request(1.0f, false);
		Check(StepTo(Phase::Idle), "a capture from the menu ends");
		RunWorker();
		Check(!delivered.empty() && delivered == lastResult && std::filesystem::exists(delivered), "the player gets the zip");
		std::filesystem::remove(lastResult);
	}

	/** @brief The files a zip is made from may be deleted only when a_whenWhole runs: never after a cancel, however late. */
	void TestWholeZip()
	{
		int whole = 0;
		const auto whenWhole = [&] {
			++whole;
			Check(lastResult.extension() == ".zip" && std::filesystem::exists(lastResult), "the zip has its name when it is reported as whole");
		};
		const auto package = [&](bool a_cancelInWrite) {
			const auto write = [a_cancelInWrite](Writer& a_writer) {
				a_writer.Text("logs/last.log", "the only copy");
				if (a_cancelInWrite)
					Cancel();
			};
			lastResult.clear();
			Check(PackageFiles("last session", write, whenWhole), "files are packaged");
		};
		const auto ended = [&](const std::string& a_name) {
			Check(StepTo(Phase::Idle), std::format("the packaging cancelled {} ends", a_name));
			RunWorker();
			Check(whole == 0 && lastResult.empty() && CaptureFolders() == 0, std::format("a packaging cancelled {} does not let go of its files", a_name));
		};
		package(false);
		Cancel();
		ended("before it ran");
		package(true);
		ended("while it wrote");
		package(false);
		RunWorker();
		Check(CaptureFolders() == 1, "the zip is there before the render thread knows");
		Cancel();
		ended("after the zip was made");
		package(false);
		Check(StepTo(Phase::Idle), "the packaging ends");
		Check(whole == 1, "a whole zip is reported once");
		std::filesystem::remove(lastResult);
	}

	/** @brief Files that are already there become a zip without a window. */
	void TestFiles()
	{
		lastResult.clear();
		calls.clear();
		const auto write = [](Writer& a_writer) { a_writer.Text("faults/crash.log", "it faulted"); };
		Request(1.0f, true);
		Check(StepTo(Phase::Recording, false), "a capture runs");
		Check(!PackageFiles("last session", write), "files are not packaged while a capture runs");
		Cancel();
		RunWorker();
		calls.clear();
		Check(PackageFiles("last session", write), "files are packaged");
		// The worker holds the packaging, and no zip shows before it is whole.
		for (int i = 0; i < 3; ++i)
			Present(false);
		Check(CurrentPhase() == Phase::Packaging && lastResult.empty(), "the packaging waits for its worker");
		for (const auto& entry : std::filesystem::directory_iterator(root))
			Check(entry.path().extension() != ".zip", "no zip has its name before it is whole");
		Check(StepTo(Phase::Idle), "the packaging ends");
		Check(calls.empty(), "no section of a capture ran for the files");
		Check(lastResult.extension() == ".zip", "the files give a zip");
		if (lastResult.extension() == ".zip") {
			const auto files = Unzip(lastResult);
			Check(files.contains("faults/crash.log") && files.at("faults/crash.log") == "it faulted", "the zip holds the files");
			Check(files.size() == 2 && files.contains("manifest.json"), "the zip holds nothing else");
			std::filesystem::remove(lastResult);
		}
		Check(PackageFiles("last session", [](Writer&) { throw std::runtime_error("fault"); }), "a failing write is packaged");
		Check(StepTo(Phase::Idle), "the failing packaging ends");
		const auto manifest = nlohmann::json::parse(Unzip(lastResult).at("manifest.json"));
		Check(StartsWith(manifest["sections"], "last session", "failed in Write: fault"), "the failed write is noted under its name");
		std::filesystem::remove(lastResult);
	}
}

int main(int a_argc, char** a_argv)
{
	const bool leak = a_argc > 1 && std::string_view(a_argv[1]) == "leak";
	// A Greek and a Cyrillic letter: no code page but UTF-8 has both, so every path here is one that a user name can make.
	root = std::filesystem::temp_directory_path() / std::format(L"cs-capture-tests-\u03A9\u0416-{}", std::chrono::steady_clock::now().time_since_epoch().count());
	std::filesystem::create_directories(root);
	SetHost({
		.folder = [] { return root; },
		.keys = [] { return Keys{ .frame = frame, .renderFrame = frame, .snapshot = frame, .qpc = frame }; },
		.menuOpen = [] { return menuOpen; },
		.log = [](Severity, std::string_view) {},
		.copyLog =
			[](const std::filesystem::path& a_file) {
				std::ofstream(a_file) << "log";
				++logCopies;
				return [] { --logCopies; };
			},
		.deliver = [](const std::filesystem::path& a_zip) { delivered = a_zip; },
		.written = [](const std::filesystem::path& a_result, const std::string&) { lastResult = a_result; },
	});
	SetThread(Thread::Worker, [](std::string_view, std::function<void()> a_job) {
		worker.push_back(std::move(a_job));
		return true;
	});

	Add("good", Stage::Window);
	Add("played", Stage::AsPlayed, { .polls = 3 });
	Add("second", Stage::Contents, { .polls = 3 }, 5);
	Add("first", Stage::Contents, { .polls = 3 }, 1);
	Add("finish", Stage::Finish);
	for (const auto& [name, call] : kFaulty)
		Add(name, Stage::Window, { .throwIn = call });
	Add("bad job", Stage::Window, { .throwIn = "Job" });
	Add("never", Stage::Window, { .never = true });
	Add("never priming", Stage::Contents, { .never = true }, 9);
	Add("late", Stage::Window, { .never = true, .settlesLate = true });
	if (leak) {
		Add("leak", Stage::Window, { .leak = true });
		Request(1.0f, true);
		StepTo(Phase::Recording);
		Cancel();
		const auto armed = StillArmed();
		RunWorker();
		std::filesystem::remove_all(root);
		std::printf("still armed: %zu\n", armed.size());
		return armed.size() == 1 && armed.front() == "leak" ? 0 : 1;
	}
	RegisterRing({ .name = "ring" }, [](const Keys&, const Keys&) { return Files{ { "ring.txt", "ring" } }; });
	RegisterSnapshot("snap.txt", Thread::Worker, Moment::StartAndEnd, [](std::string_view a_label) { return std::string(a_label); });
	RegisterSnapshot("path.txt", Thread::Worker, Moment::End, [](std::string_view) {
		char* profile = nullptr;
		_dupenv_s(&profile, nullptr, "USERPROFILE");
		std::string text = std::string("at ") + (profile ? profile : "") + "\\Documents";
		std::free(profile);
		return text;
	});

	// The menu holds an armed capture.
	menuOpen = true;
	Request(1.0f, false);
	for (int i = 0; i < 5; ++i)
		Present();
	Check(CurrentPhase() == Phase::Armed, "a capture waits for the menu to close");
	Cancel();
	menuOpen = false;

	TestFaults();
	for (const bool late : { false, true }) {
		TestCancel(Phase::Armed, "armed", late);
		TestCancel(Phase::Priming, "priming", late);
		TestCancel(Phase::Recording, "recording", late);
		TestCancel(Phase::Finishing, "finishing", late);
	}
	// Packaging needs the worker's earlier jobs done, so only the packaging itself waits.
	Request(1.0f, true);
	Check(StepTo(Phase::Finishing), "finishing comes");
	while (CurrentPhase() == Phase::Finishing)
		Present(false), CurrentPhase() == Phase::Finishing ? RunWorker() : void();
	Check(CurrentPhase() == Phase::Packaging, "packaging comes");
	lastResult.clear();
	Cancel();
	Check(StillArmed().empty(), "nothing is armed after a cancel while packaging");
	Check(StepTo(Phase::Idle), "the cancel while packaging ends");
	RunWorker();
	Check(CaptureFolders() == 0 && lastResult.empty(), "the cancel while packaging leaves no files and no result");

	TestFiles();
	TestWholeZip();
	TestRedaction();
	TestJsonText();
	TestUnreadableFile();
	TestSameSecond();
	TestLateCancel();

	// A capture still works after every cancel.
	TestFaults();

	std::error_code error;
	std::filesystem::remove_all(root, error);
	return failures ? 1 : 0;
}
