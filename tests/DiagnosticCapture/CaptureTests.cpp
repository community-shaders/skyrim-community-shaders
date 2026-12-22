// The capture's core with a small host: a worker whose jobs run when the test says, sections with every fault, and a cancel in every phase.

#include "Capture.h"
#include "Helpers.h"
#include "Section.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>

using namespace Diagnostics::Capture;
using namespace std::chrono_literals;

namespace
{
	int failures = 0;

	void Check(bool a_ok, std::string_view a_what)
	{
		if (a_ok)
			return;
		++failures;
		std::printf("FAILED: %.*s\n", static_cast<int>(a_what.size()), a_what.data());
	}

	std::filesystem::path root;
	std::deque<std::function<void()>> worker;
	std::uint32_t frame = 0;
	bool menuOpen = false;
	int logCopies = 0;
	std::filesystem::path lastResult;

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
		std::size_t bytes = 2;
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
			a_writer.Text(name + ".txt", std::string(behaviour.bytes, 'x'));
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

	void Add(std::string a_name, Stage a_stage, Behaviour a_behaviour = {}, int a_order = 0, Perturbs a_perturbs = Perturbs::No)
	{
		Register({ .name = a_name, .stage = a_stage, .perturbs = a_perturbs, .maxBytes = 100, .deadline = 200ms, .order = a_order },
			std::make_unique<Tester>(a_name, std::move(a_behaviour)));
	}

	std::string ReadAll(const std::filesystem::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary);
		return { std::istreambuf_iterator<char>(in), {} };
	}

	/** @brief Unzips a_zip with Windows' tar and returns its files by name inside the capture's folder. */
	std::map<std::string, std::string> Unzip(const std::filesystem::path& a_zip)
	{
		const auto out = root / "unzipped";
		std::filesystem::remove_all(out);
		std::filesystem::create_directories(out);
		wchar_t* windows = nullptr;
		_wdupenv_s(&windows, nullptr, L"SystemRoot");
		const auto command = L"\"\"" + std::wstring(windows ? windows : L"C:\\Windows") + L"\\System32\\tar.exe\" -xf \"" + a_zip.wstring() + L"\" -C \"" + out.wstring() + L"\"\"";
		std::free(windows);
		Check(_wsystem(command.c_str()) == 0, "the zip can be read");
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
		Check(StartsWith(sections, "bad begin", "failed in Begin: fault"), "a throw in Begin is noted");
		Check(StartsWith(sections, "bad poll", "failed in Poll: fault"), "a throw in Poll is noted");
		Check(StartsWith(sections, "bad sample", "failed in Sample: fault"), "a throw in Sample is noted");
		Check(StartsWith(sections, "bad end", "failed in End: fault"), "a throw in End is noted");
		Check(StartsWith(sections, "bad write", "failed in Write: fault"), "a throw in Write is noted");
		Check(StartsWith(sections, "bad job job", "failed: fault"), "a throw in a job is noted");
		Check(StartsWith(sections, "never", "timed out"), "a section that never finishes is noted");
		Check(StartsWith(sections, "never priming", "timed out"), "a section that never finishes before the window is noted");
		Check(StartsWith(sections, "large.txt", "left out"), "a file over the limit is noted");
		Check(StartsWith(sections, "late.txt", "ok"), "a section that settles at its deadline is written");
		Check(StartsWith(sections, "good.txt", "ok") && files.at("good.txt") == "xx", "the good section's file is written");
		Check(files.contains("good-job.txt"), "a job's file is written");
		Check(!files.contains("large.txt") && !files.contains("never.txt"), "a dropped section writes nothing");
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
	root = std::filesystem::temp_directory_path() / std::format("cs-capture-tests-{}", std::chrono::steady_clock::now().time_since_epoch().count());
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
		.written = [](const std::filesystem::path& a_result, const std::string&) { lastResult = a_result; },
	});
	SetThread(Thread::Worker, [](std::string_view, std::function<void()> a_job) {
		worker.push_back(std::move(a_job));
		return true;
	});

	Add("good", Stage::Window);
	Add("played", Stage::AsPlayed, { .polls = 3 });
	Add("second", Stage::Contents, { .polls = 3 }, 5, Perturbs::Yes);
	Add("first", Stage::Contents, { .polls = 3 }, 1, Perturbs::Yes);
	Add("finish", Stage::Finish);
	Add("large", Stage::Window, { .bytes = 101 });
	for (const char* call : { "Begin", "Poll", "Sample", "End", "Write", "Job" }) {
		std::string name = std::string("bad ") + call;
		name[4] = static_cast<char>(std::tolower(name[4]));
		Add(name, Stage::Window, { .throwIn = call });
	}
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

	// A capture still works after every cancel.
	TestFaults();

	std::error_code error;
	std::filesystem::remove_all(root, error);
	std::printf("%d failures\n", failures);
	return failures ? 1 : 0;
}
