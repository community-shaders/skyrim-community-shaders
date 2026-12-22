#pragma once

// The core's own state: the registry and the capture that runs. The render thread owns a Session until packaging, then the worker does. The
// hand-over is the packaging job's post, and back it is Session::packaged.

#include "Capture.h"
#include "Section.h"

#include <chrono>

namespace Diagnostics::Capture
{
	using Clock = std::chrono::steady_clock;

	struct Entry
	{
		Section section;
		std::unique_ptr<Contributor> contributor;
	};

	/** @brief One registered section in the capture that runs. */
	struct Running
	{
		enum class State : std::uint8_t
		{
			Waiting,  // its stage has not come
			Begun,
			Ready,    // its Poll returned true: before the window's end the next stage may start, after it the section can be written
			Dropped,  // skipped, failed or timed out: noted, nothing of it is on, nothing is written
		};
		Entry* entry = nullptr;
		State state = State::Waiting;
		Clock::time_point deadline;
		std::vector<std::shared_ptr<Answer>> answers;

		bool Live() const { return state == State::Begun || state == State::Ready; }
	};

	struct Session
	{
		using Notes = std::vector<std::pair<std::string, std::string>>;

		std::uint32_t id = 0;
		std::shared_ptr<FolderHold> folder;
		float seconds = 10.0f;
		bool fromMenu = true;
		std::chrono::system_clock::time_point startWall;
		Clock::time_point start, end;
		Keys startKeys, endKeys;
		bool ended = false;
		std::vector<Running> sections;  // by stage, then order
		std::unique_ptr<Entry> own;     // PackageFiles' section, which is not in the registry
		Notes notes;                    // the manifest's sections; a later note under the same key replaces the earlier one
		std::function<void()> stopLog;

		// The packaging's result, read by the render thread once packaged is set.
		std::filesystem::path result;
		std::string error;
		std::atomic<bool> packaged{ false };

		const std::filesystem::path& Dir() const { return folder->path; }
		bool Cancelled() const { return folder->cancelled.load(std::memory_order_acquire); }

		/** @brief Whether every answer of a_section is done. */
		static bool Answered(const Running& a_section);
		/** @brief Notes the answers of a_section that did not come, and forgets them. */
		void NoteLate(Running& a_section);
	};

	const Host& TheHost();
	/** @brief Posts a_job to a_thread. False when it will not run. */
	bool PostTo(Thread a_thread, std::string_view a_name, std::function<void()> a_job);
	/** @brief The registry, by stage, then order. */
	std::vector<Entry>& Registry();

	/** @brief Writes every section's files and the manifest, and zips the folder. Sets the session's result. Packaging worker. */
	void Package(Session& a_session);
}
