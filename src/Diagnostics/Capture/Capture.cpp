// The capture's state machine. Render thread, except where a function says otherwise.

#include "Capture.h"

#include "Session.h"

#include <algorithm>
#include <array>
#include <ctime>
#include <exception>
#include <format>
#include <optional>

namespace Diagnostics::Capture
{
	namespace
	{
		constexpr auto kMenuClosedDelay = std::chrono::seconds(2);

		// Written by the render thread. Other threads read it.
		std::atomic<Phase> phase{ Phase::Idle };

		Host host;
		std::array<Post, static_cast<std::size_t>(Thread::Count)> threads;

		std::shared_ptr<Session> session;
		Stage stage = Stage::AsPlayed;  // while priming
		std::uint32_t nextId = 1;
		float armedSeconds = 10.0f;
		bool armedImmediate = false;
		std::optional<Clock::time_point> menuClosedSince;
		float progress = 0.0f;
		std::filesystem::path lastResult;
		std::string lastError;

		const char* ThreadName(Thread a_thread)
		{
			switch (a_thread) {
			case Thread::Render:
				return "render thread";
			case Thread::Game:
				return "game thread";
			case Thread::SceneLane:
				return "scene lane";
			default:
				return "worker";
			}
		}

		std::string Stamp(std::chrono::system_clock::time_point a_time)
		{
			const auto t = std::chrono::system_clock::to_time_t(a_time);
			std::tm local{};
			localtime_s(&local, &t);
			char text[32]{};
			std::strftime(text, sizeof(text), "%Y%m%d-%H%M%S", &local);
			return text;
		}

		void Log(std::string a_line, Severity a_severity = Severity::Info) { host.log(a_severity, a_line); }

		/** @brief Turns off everything of a section. */
		void TurnOff(Running& a_section)
		{
			a_section.state = Running::State::Dropped;
			a_section.answers.clear();
			std::string why = "it threw";
			try {
				a_section.entry->contributor->Cancel();
				return;
			} catch (const std::exception& e) {
				why = e.what();
			} catch (...) {
			}
			Log(std::format("[Capture] {}: {} could not be cancelled: {}", session->id, a_section.entry->section.name, why), Severity::Error);
		}

		/** @brief Ends a section that cannot go on: its note, and everything of it turned off. */
		void Drop(Running& a_section, std::string a_state)
		{
			const auto& name = a_section.entry->section.name;
			Log(std::format("[Capture] {}: {}: {}", session->id, name, a_state), Severity::Error);
			session->notes.emplace_back(name, std::move(a_state));
			TurnOff(a_section);
		}

		/** @brief Runs one of a_section's calls. A throw drops the section, and a_fallback is returned. */
		template <class R, class F>
		R Guarded(Running& a_section, const char* a_call, R a_fallback, F&& a_function)
		{
			try {
				return a_function(*a_section.entry->contributor);
			} catch (const std::exception& e) {
				Drop(a_section, std::format("failed in {}: {}", a_call, e.what()));
			} catch (...) {
				Drop(a_section, std::format("failed in {}", a_call));
			}
			return a_fallback;
		}

		void Begin(Running& a_section)
		{
			const auto& section = a_section.entry->section;
			a_section.state = Running::State::Begun;
			a_section.deadline = Clock::now() + section.deadline;
			const bool runs = Guarded(a_section, "Begin", false, [&](Contributor& a_contributor) {
				if (auto why = a_contributor.Unavailable(); !why.empty()) {
					session->notes.emplace_back(section.name, "skipped: " + why);
					a_section.state = Running::State::Dropped;
					return false;
				}
				Context context(*session, a_section);
				a_contributor.Begin(context);
				return true;
			});
			if (runs && section.perturbs == Perturbs::Yes)
				Log(std::format("[Capture] {}: {} runs from now on and changes the frames it runs in", session->id, section.name));
		}

		/** @brief Asks a section whether it is done. Past its deadline it is settled or dropped. True when nothing waits for it. */
		bool Settled(Running& a_section, bool a_answers)
		{
			if (a_section.state != Running::State::Begun)
				return true;
			const bool late = Clock::now() > a_section.deadline;
			const auto poll = [&](bool a_last) {
				return Guarded(a_section, "Poll", false, [&](Contributor& a_contributor) {
					Context context(*session, a_section, a_last);
					return a_contributor.Poll(context);
				});
			};
			const bool answered = !a_answers || Session::Answered(a_section);
			if (!late && !answered)
				return false;
			const bool done = poll(late);
			if (a_section.state == Running::State::Dropped)
				return true;
			if (!done && !late)
				return false;
			if (!done) {
				Drop(a_section, std::format("timed out: not done after {} ms", a_section.entry->section.deadline.count()));
				return true;
			}
			if (a_answers)
				session->NoteLate(a_section);
			a_section.state = Running::State::Ready;
			return true;
		}

		void StartWindow()
		{
			auto& s = *session;
			s.start = Clock::now();
			s.startKeys = host.keys();
			progress = 0.0f;
			Log(std::format("[Capture] {}: started for {:.0f} s at frame {}", s.id, s.seconds, s.startKeys.frame));
			for (auto& section : s.sections)
				if (section.entry->section.stage == Stage::Window)
					Begin(section);
			phase.store(Phase::Recording, std::memory_order_release);
		}

		/** @brief The stages before the window. Contents sections run one at a time: each may change what the next would see. */
		void Prime()
		{
			auto& sections = session->sections;
			if (stage == Stage::AsPlayed) {
				bool settled = true;
				for (auto& section : sections)
					if (section.entry->section.stage == Stage::AsPlayed)
						settled &= Settled(section, false);
				if (!settled)
					return;
				stage = Stage::Contents;
			}
			for (auto& section : sections) {
				if (section.entry->section.stage != Stage::Contents)
					continue;
				if (section.state == Running::State::Waiting) {
					Begin(section);
					if (section.state == Running::State::Begun)
						return;
				}
				if (!Settled(section, false))
					return;
			}
			StartWindow();
		}

		void EndWindow()
		{
			auto& s = *session;
			s.end = Clock::now();
			s.endKeys = host.keys();
			s.endKeys.renderFrame = std::max(s.endKeys.renderFrame, s.startKeys.renderFrame);
			s.ended = true;
			Log(std::format("[Capture] {}: the window ended at frame {}", s.id, s.endKeys.frame));
			for (auto& section : s.sections) {
				if (section.Live())
					Guarded(section, "End", false, [&](Contributor& a_contributor) {
						Context context(s, section);
						a_contributor.End(context);
						return true;
					});
				else if (section.entry->section.stage == Stage::Finish)
					Begin(section);
				// Every section is asked again: its last results come after the window.
				if (section.Live()) {
					section.state = Running::State::Begun;
					section.deadline = Clock::now() + section.entry->section.deadline;
				}
			}
			phase.store(Phase::Finishing, std::memory_order_release);
		}

		void StartPackaging()
		{
			auto& s = *session;
			Log(std::format("[Capture] {}: packaging {}", s.id, s.Dir().string()));
			if (s.stopLog)
				std::exchange(s.stopLog, {})();
			phase.store(Phase::Packaging, std::memory_order_release);
			const bool posted = PostTo(Thread::Worker, "capture packaging", [packaged = session] {
				try {
					Package(*packaged);
				} catch (const std::exception& e) {
					packaged->error = std::format("packaging failed: {}", e.what());
					packaged->result = packaged->Dir();
				}
				packaged->packaged.store(true, std::memory_order_release);
			});
			if (!posted) {
				s.error = "the packaging could not run, so the capture is left as a folder";
				s.result = s.Dir();
				s.packaged.store(true, std::memory_order_release);
			}
		}

		void Finish()
		{
			bool settled = true;
			for (auto& section : session->sections)
				settled &= Settled(section, true);
			if (settled)
				StartPackaging();
		}

		/** @brief Ends the capture whose packaging is done. */
		void Close()
		{
			auto done = std::exchange(session, {});
			phase.store(Phase::Idle, std::memory_order_release);
			if (done->Cancelled())
				return;
			lastResult = done->result;
			lastError = done->error;
			Log(std::format("[Capture] {}: written to {}{}", done->id, lastResult.string(), lastError.empty() ? "" : " (" + lastError + ")"));
			host.written(lastResult, lastError);
		}

		void Refuse(std::string a_error)
		{
			lastError = std::move(a_error);
			Log("[Capture] not taken: " + lastError, Severity::Error);
			session.reset();
			phase.store(Phase::Idle, std::memory_order_release);
		}

		/** @brief A new session with its folder made, or null when it was refused. */
		std::shared_ptr<Session> Open()
		{
			const auto root = host.folder();
			if (root.empty()) {
				Refuse("no log directory");
				return nullptr;
			}
			auto s = std::make_shared<Session>();
			s->id = nextId++;
			s->startWall = std::chrono::system_clock::now();
			s->folder = std::make_shared<FolderHold>(root / ("CS-Capture-" + Stamp(s->startWall)));
			std::error_code error;
			std::filesystem::create_directories(s->Dir(), error);
			if (error) {
				Refuse(std::format("could not create {}: {}", s->Dir().string(), error.message()));
				return nullptr;
			}
			return s;
		}

		/** @brief The one section of PackageFiles. */
		class FilesSection final : public Contributor
		{
		public:
			explicit FilesSection(std::function<void(Writer&)> a_write) :
				write(std::move(a_write)) {}
			void Write(Writer& a_writer) override { write(a_writer); }

		private:
			const std::function<void(Writer&)> write;
		};

		void Start()
		{
			auto s = Open();
			if (!s)
				return;
			s->seconds = armedSeconds;
			s->fromMenu = !armedImmediate;
			// The log first, so that everything a section logs is in it.
			try {
				s->stopLog = host.copyLog(s->Dir() / "capture.log");
			} catch (const std::exception& e) {
				s->notes.emplace_back("capture.log", std::format("failed: {}", e.what()));
			}
			for (auto& entry : Registry())
				s->sections.push_back({ .entry = &entry });
			session = std::move(s);
			stage = Stage::AsPlayed;
			phase.store(Phase::Priming, std::memory_order_release);
			for (auto& section : session->sections)
				if (section.entry->section.stage == Stage::AsPlayed)
					Begin(section);
		}
	}

	const Host& TheHost() { return host; }
	void SetHost(Host a_host) { host = std::move(a_host); }
	void SetThread(Thread a_thread, Post a_post) { threads[static_cast<std::size_t>(a_thread)] = std::move(a_post); }

	bool PostTo(Thread a_thread, std::string_view a_name, std::function<void()> a_job)
	{
		if (a_thread == Thread::Render) {
			a_job();
			return true;
		}
		const auto& post = threads[static_cast<std::size_t>(a_thread)];
		return post && post(a_name, std::move(a_job));
	}

	std::vector<Entry>& Registry()
	{
		static std::vector<Entry> registry;
		return registry;
	}

	void Register(Section a_section, std::unique_ptr<Contributor> a_contributor)
	{
		auto& registry = Registry();
		if (a_section.stage == Stage::AsPlayed && a_section.perturbs == Perturbs::Yes)
			a_section.stage = Stage::Contents;
		const auto before = [](const Section& a_left, const Section& a_right) {
			return a_left.stage != a_right.stage ? a_left.stage < a_right.stage : a_left.order < a_right.order;
		};
		const auto at = std::ranges::find_if(registry, [&](const Entry& a_entry) { return before(a_section, a_entry.section); });
		registry.insert(at, Entry{ std::move(a_section), std::move(a_contributor) });
	}

	bool Session::Answered(const Running& a_section)
	{
		return std::ranges::all_of(a_section.answers, [](const auto& a_answer) { return a_answer->IsDone(); });
	}

	void Session::NoteLate(Running& a_section)
	{
		std::erase_if(a_section.answers, [&](const auto& a_answer) {
			if (a_answer->IsDone())
				return false;
			notes.emplace_back(a_answer->name, std::format("timed out: no answer within {} ms", a_section.entry->section.deadline.count()));
			return true;
		});
	}

	FolderHold::~FolderHold()
	{
		if (!cancelled.load(std::memory_order_acquire))
			return;
		(void)PostTo(Thread::Worker, "capture cancel", [folder = path] {
			std::error_code error;
			std::filesystem::remove_all(folder, error);
		});
	}

	void Answer::File(std::string a_file, std::string a_text, std::string a_section)
	{
		files.push_back({ std::move(a_file), std::move(a_text), std::move(a_section) });
	}
	void Answer::Note(std::string a_section, std::string a_state) { notes.emplace_back(std::move(a_section), std::move(a_state)); }

	std::uint32_t Context::Id() const { return session.id; }
	float Context::Seconds() const { return session.seconds; }
	Keys Context::Now() const { return host.keys(); }
	const Keys& Context::Start() const { return session.startKeys; }
	const Keys& Context::End() const { return session.endKeys; }
	bool Context::Ended() const { return session.ended; }
	const std::filesystem::path& Context::Folder() const { return session.Dir(); }
	std::shared_ptr<const void> Context::Hold() const { return session.folder; }
	void Context::Note(std::string a_section, std::string a_state) { session.notes.emplace_back(std::move(a_section), std::move(a_state)); }

	std::filesystem::path Context::Folder(std::string_view a_name) const
	{
		auto folder = session.Dir() / a_name;
		std::filesystem::create_directories(folder);
		return folder;
	}

	std::shared_ptr<Answer> Context::Expect(std::string a_name)
	{
		return section.answers.emplace_back(std::make_shared<Answer>(std::move(a_name), session.folder));
	}

	void Context::RunOn(Thread a_thread, std::string a_name, std::function<void(Answer&)> a_job)
	{
		const auto answer = Expect(a_name);
		const bool posted = PostTo(a_thread, a_name, [answer, a_name, job = std::move(a_job)] {
			if (!answer->Cancelled()) {
				try {
					job(*answer);
				} catch (const std::exception& e) {
					answer->Note(a_name, std::format("failed: {}", e.what()));
				} catch (...) {
					answer->Note(a_name, "failed");
				}
			}
			answer->Done();
		});
		if (!posted) {
			answer->Note(a_name, std::format("failed: the {} refused the work", ThreadName(a_thread)));
			answer->Done();
		}
	}

	void Request(float a_seconds, bool a_immediate)
	{
		const auto now = phase.load(std::memory_order_relaxed);
		if (now == Phase::Armed && a_immediate)
			armedImmediate = true;
		if (now != Phase::Idle)
			return;
		armedSeconds = std::clamp(a_seconds, 1.0f, 120.0f);
		armedImmediate = a_immediate;
		menuClosedSince.reset();
		lastError.clear();
		phase.store(Phase::Armed, std::memory_order_release);
		Log(std::format("[Capture] armed for {:.0f} s{}", armedSeconds, a_immediate ? "" : "; it starts once the menu is closed"));
	}

	bool PackageFiles(std::string a_name, std::function<void(Writer&)> a_write)
	{
		if (phase.load(std::memory_order_relaxed) != Phase::Idle)
			return false;
		lastError.clear();
		auto s = Open();
		if (!s)
			return false;
		s->seconds = 0.0f;
		s->start = s->end = Clock::now();
		s->startKeys = s->endKeys = host.keys();
		s->ended = true;
		s->own = std::make_unique<Entry>(Section{ .name = std::move(a_name), .stage = Stage::Finish }, std::make_unique<FilesSection>(std::move(a_write)));
		s->sections.push_back({ .entry = s->own.get(), .state = Running::State::Ready });
		session = std::move(s);
		StartPackaging();
		return true;
	}

	void Cancel()
	{
		const auto now = phase.load(std::memory_order_relaxed);
		if (now == Phase::Armed)
			phase.store(Phase::Idle, std::memory_order_release);
		if (!session)
			return;
		Log(std::format("[Capture] {}: cancelled", session->id));
		session->folder->cancelled.store(true, std::memory_order_release);
		// The worker has it: it stops at the next section, and Close follows. Nothing of a section is on by now.
		if (now == Phase::Packaging)
			return;
		for (auto& section : session->sections)
			if (section.Live())
				TurnOff(section);
		if (session->stopLog)
			std::exchange(session->stopLog, {})();
		phase.store(Phase::Idle, std::memory_order_release);
		session.reset();
	}

	Status GetStatus()
	{
		return { .phase = phase.load(std::memory_order_relaxed), .progress = progress, .lastResult = lastResult, .lastError = lastError };
	}

	Phase CurrentPhase() { return phase.load(std::memory_order_acquire); }

	std::vector<std::string> StillArmed()
	{
		std::vector<std::string> armed;
		for (const auto& entry : Registry())
			if (entry.contributor->Armed())
				armed.push_back(entry.section.name);
		return armed;
	}

	void OnPresent()
	{
		switch (phase.load(std::memory_order_relaxed)) {
		case Phase::Idle:
			break;
		case Phase::Armed:
			{
				const auto now = Clock::now();
				if (armedImmediate)
					Start();
				else if (host.menuOpen())
					menuClosedSince.reset();
				else if (!menuClosedSince)
					menuClosedSince = now;
				else if (now - *menuClosedSince >= kMenuClosedDelay)
					Start();
				break;
			}
		case Phase::Priming:
			Prime();
			break;
		case Phase::Recording:
			{
				for (auto& section : session->sections)
					if (section.Live())
						Guarded(section, "Sample", false, [&](Contributor& a_contributor) {
							Context context(*session, section);
							a_contributor.Sample(context);
							return true;
						});
				const auto elapsed = std::chrono::duration<float>(Clock::now() - session->start).count();
				progress = std::min(1.0f, elapsed / session->seconds);
				if (elapsed >= session->seconds)
					EndWindow();
				break;
			}
		case Phase::Finishing:
			Finish();
			break;
		case Phase::Packaging:
			if (session->packaged.load(std::memory_order_acquire))
				Close();
			break;
		}
	}
}
