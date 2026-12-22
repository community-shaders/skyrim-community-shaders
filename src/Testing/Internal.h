#pragma once

// The test runner's shared state, for its own files only. Everything here is guarded by Run().mutex unless it says otherwise.

#include "Testing/Testing.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace Testing
{
	/** @brief One step of the configuration. */
	struct Step
	{
		std::string at;  // a milestone, or "previous"
		std::uint32_t frames = 0;
		std::string command;  // "do"
		std::string arg;
		std::string wait;
		// "adopted": the step runs once the frame revision that holds the previous step's writes is adopted. Empty: none.
		std::string awaitCondition;
		double waitSeconds = 0.0;  // 0: timeouts.step_wait
	};

	/** @brief The resolved configuration (CommunityShaders-Test.json). */
	struct Config
	{
		std::string name, runId;
		std::filesystem::path runDir;
		std::vector<std::string> featuresDisabled;
		std::vector<std::string> featuresEnabled;
		std::string save, cell;
		double launchTimeout = 60, compileTimeout = 600, loadTimeout = 120, stepWait = 60;
		std::vector<Step> steps;
		std::string expectReach;
		std::vector<std::string> expectShots;
		std::vector<std::string> expectNoLog;
		// expect.live_frames: at the exit, in a world frame, two shots this many frames apart (_live-a, _live-b). The harness fails a
		// run whose two are the same image: a frozen final target. 0: no such shots.
		std::uint32_t expectLiveFrames = 0;
	};

	/** @brief A milestone's time (seconds since the plugin loaded) and frame (the step clock: game frames). */
	struct Milestone
	{
		std::string name;
		double t = 0.0;
		std::uint32_t frame = 0;
	};

	/** @brief The milestones in the order they are reached. */
	inline constexpr const char* kMilestones[] = { "plugin", "data-loaded", "shaders-ready", "main-menu", "pipelines-ready", "load-start", "loading-screen", "held-frame", "world-ready" };

	/** @brief Whether a_name is a milestone. */
	bool IsMilestone(std::string_view a_name);

	struct RunState
	{
		std::mutex mutex;
		bool configured = false;
		Config config;
		std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

		// Config echo.
		std::size_t applied = 0;
		std::vector<std::string> unknown;    // names no registry knows: config-error
		std::vector<std::string> unchecked;  // DCLF feature switches that could not be checked (DCLF did not install)

		// Lifecycle.
		std::vector<Milestone> occurrences;  // every milestone reached, repeats included
		std::string phase = "boot";
		std::uint32_t frame = 0;        // the step clock: game updates, and Presents outside a game update
		std::uint32_t renderFrame = 0;  // Presents
		double fps = 0.0;

		// Steps.
		std::size_t stepIndex = 0;
		std::string stepState;
		std::vector<std::string> shots;

		// SetReport's values, the status file's "report" object.
		nlohmann::json report = nlohmann::json::object();

		std::string lastError;
		std::string outcome, reason;
		std::string faultAddress, faultMarkers;
	};

	/** @brief The run's state. */
	RunState& Run();

	/** @brief Seconds since the plugin loaded. */
	double Now();

	/** @brief Records a milestone now at a_frame. Caller holds the mutex. Writes the status file after unlocking is the caller's job. */
	void RecordMilestone(std::string_view a_name, std::uint32_t a_frame);

	/** @brief The first occurrence of a milestone, if reached. Caller holds the mutex. */
	const Milestone* FindMilestone(std::string_view a_name);

	/** @brief Writes the status file now (temporary file, then rename). Takes the mutex. Does nothing outside a test run. */
	void WriteStatus();

	/** @brief The status file writer's thread: about once a second, and the phase timeouts. */
	void StartStatusThread();

	/**
	 * @brief A final outcome. The first one wins. It is logged, written to the status file and the logs are flushed. Then, when
	 * a_exitAfterMs is set, the process ends that much later (from another thread when a_exitAfterMs is above zero).
	 */
	void Finish(std::string_view a_outcome, std::string a_reason, std::optional<std::uint32_t> a_exitAfterMs);

	/** @brief Sets a non-final outcome field early (config-error found at load). The run goes on so the harness sees the status. */
	void NoteConfigError(std::string a_reason);

	/** @brief The no_log substrings the log watcher found so far, each with its first line. Takes its own lock. */
	std::vector<std::pair<std::string, std::string>> NoLogHits();

	/** @brief Lifecycle: per Present. Render thread. a_frame is the step clock (game frames), a_renderFrame the Present count. */
	void UpdateLifecycle(std::uint32_t a_frame, std::uint32_t a_renderFrame);

	/** @brief Lifecycle: the phase timeouts, from the status thread and from Present. */
	void CheckPhaseTimeouts();

	/**
	 * @brief Lifecycle: native, and the render thread did not run at any frame since the last world-ready (the world was drawn on
	 * Main::DrawFrame, for example under a menu that stayed open). Caller holds the run's lock.
	 */
	bool WorldNeverRouted();

	/** @brief Steps: per game update, and per Present outside a game update. a_frame is the step clock (game frames). */
	void RunSteps(std::uint32_t a_frame);

	/** @brief Commands: runs a registered command. Render thread. */
	bool RunCommand(const std::string& a_name, const std::string& a_arg, std::string& a_error);

	/** @brief Commands: the generic commands (Commands.cpp, PlayerInput.cpp, SettingCommands.cpp), registered at load. */
	void RegisterGenericCommands();

	/** @brief Commands: the work some commands spread over frames (move, turn, cast). Once per step clock frame. */
	void TickCommands();

	/** @brief Turns the player's heading by a_radians, on the main thread. */
	void TurnPlayer(float a_radians);

	/** @brief Carries the player a_units forward along its heading, on the main thread. */
	void MovePlayer(float a_units);

	/** @brief A mapped key event of the "dikey" command, sent in the next input poll; a held one again every poll until released. */
	struct HeldKey
	{
		std::uint32_t code = 0;
		std::string userEvent;
		float held = 0.0f;  // seconds, as the engine's held events carry
		bool down = true;   // a press, else a release
		bool hold = true;   // sent again every poll
		bool sent = false;
	};

	/** @brief The mapped keys to send or keep sending. Main thread. */
	std::vector<HeldKey>& HeldKeys();

	/** @brief Sends a keyboard button event through the engine's input dispatch, as the device poll does. Main thread. */
	void SendDiKey(std::uint32_t a_code, const std::string& a_userEvent, float a_value, float a_held);

	/** @brief The running route's steering: the heading at its next point, on the main thread (the "route" command). */
	void SteerRoute();

	/**
	 * @brief Commands: runs a_task on the main thread, through the game-thread queue after the frame's jobs (MainTick). There the
	 * engine is on one thread and its serving thread is idle, so a coc shows the loading screen as the console's does. SKSE's
	 * tasks run in a frame job ("Main render end"): a coc there loads the cells inside the frame-job wait, with no loading
	 * screen and no Present.
	 */
	void AddTask(std::function<void()> a_task);

	/** @brief Commands: gives a_signal, which a "signal:" wait takes. Any thread. */
	void GiveSignal(const std::string& a_signal);

	/** @brief Player input (PlayerInput.cpp): registers the move, turn, look, mouse, route and fly commands. */
	void RegisterPlayerInputCommands();

	/** @brief Player input: the frame's share of a mouse sweep, a move, a turn and a route. Once per step clock frame. */
	void TickPlayerInput();

	/** @brief The "ied" command (IedProbe.cpp): Immersive Equipment Displays driven through its Papyrus API, and a node watch. */
	void RegisterIedProbeCommands();

	/** @brief The "ied" node watch's sample, queued to the main thread. Once per step clock frame. */
	void TickIedProbe();

	/** @brief The "unreported-writes" command (UnreportedWrites.cpp): plugins' direct stores into attached 3D, logged or reported. */
	void RegisterUnreportedWritesCommand();

	/** @brief The "unreported-writes" command's sample, queued to the main thread. Once per step clock frame. */
	void TickUnreportedWrites();

	/** @brief "feature" (SettingCommands.cpp): "<ShortName>=0|1" switches a feature off or on. */
	bool SetFeature(const std::string& a_arg, std::string& a_error);

	/** @brief "setting": "<ShortName>.<key>=<JSON value>", or "<ShortName>={...}" for several, written as the menu writes them. */
	bool SetSetting(const std::string& a_arg, std::string& a_error);

	/** @brief The value a_key ("a.b[3].c") names inside a_settings, or null. a_path gets the key with the names as stored. */
	json* FindSettingByKey(json& a_settings, std::string_view a_key, std::string& a_path);

	/** @brief Waits: whether a_condition holds. a_known is false for a name no one registered. Render thread. */
	bool WaitHolds(const std::string& a_condition, bool& a_known);

	/** @brief The exit command's work: checks the expectations, runs the exit reports, writes the outcome and ends the process. */
	void ExitRun();

	/** @brief The exit command: ExitRun at a later Present, once the requested shots are saved (at most 10 s later). */
	void RequestExit();

	/** @brief Validates and applies the environment, features and DCLF ini of a parsed configuration (Config.cpp). */
	void ApplySwitches(const nlohmann::json& a_config);

	/** @brief Re-checks the names that could not be checked at load, once DCLF's feature switches are registered. */
	void RecheckSwitches();
}
