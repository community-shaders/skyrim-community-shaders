#pragma once

// The core's own state. The render thread owns a Session until the packaging job's post, then the worker until it sets packaged.

#include "Capture.h"
#include "Section.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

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
			Waiting,
			Begun,
			Ready,    // its Poll returned true
			Dropped,  // skipped, failed or timed out: nothing of it is on, nothing is written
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
		std::unique_ptr<Entry> own;     // PackageFiles' section
		Notes notes;                    // the manifest's sections: the last note under a key counts
		std::function<void()> stopLog;
		std::function<void()> whenWhole;  // PackageFiles'

		// Read by the render thread once packaged is set.
		std::filesystem::path result;
		std::string error;
		std::atomic<bool> packaged{ false };

		const std::filesystem::path& Dir() const { return folder->path; }
		bool Cancelled() const { return folder->cancelled.load(std::memory_order_acquire); }

		static bool Answered(const Running& a_section);
		/** @brief Notes and forgets the answers that did not come. */
		void NoteLate(Running& a_section);
	};

	struct PrivatePath
	{
		std::wstring path;
		std::string name;
	};

	/** @brief Replaces paths in a text, whatever their letters' case, encoding (UTF-8, code page, UTF-16), slashes and JSON escaping. */
	class Redaction
	{
	public:
		explicit Redaction(const std::vector<PrivatePath>& a_paths);
		std::string operator()(std::string a_text) const;

	private:
		struct Spelling
		{
			std::string text;  // lower case
			std::string with;
		};
		std::vector<Spelling> spellings;
	};

	/** @brief ASCII letters only, so that it works on every encoding and keeps each byte's place. */
	std::string Lower(std::string a_text);
	/** @brief A path for text: path::string() gives the code page's bytes, and throws on a name outside it. */
	inline std::string Utf8(const std::filesystem::path& a_path)
	{
		const auto text = a_path.u8string();
		return { text.begin(), text.end() };
	}

	const Host& TheHost();
	/** @brief False when a_job will not run. */
	bool PostTo(Thread a_thread, std::string_view a_name, std::function<void()> a_job);
	/** @brief The registry, by stage, then order. */
	std::vector<Entry>& Registry();

	/** @brief Writes every section's files and the manifest, and zips the folder. Sets the session's result. Packaging worker. */
	void Package(Session& a_session);
}
