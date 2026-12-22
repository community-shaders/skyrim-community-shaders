#pragma once

// How code outside the core puts something into a capture. Register a Contributor at install, or use one of the helpers in Helpers.h.
//
// - Begin, Poll, Sample, End and Cancel run on the render thread and never wait. Write runs on the packaging worker and reads only what the
//   contributor already took: no engine memory, nothing another thread still changes.
// - Work for another thread goes through Context::RunOn. The core counts the answers and notes the ones that miss the deadline.
// - A contributor that throws is noted as failed and cancelled. The others go on.
// - After Cancel nothing the contributor turned on is still on. Armed says so, for the tests.
// - A contributor lives as long as the process and takes one capture at a time, so Begin starts from nothing.

#include "Host.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace Diagnostics::Capture
{
	/** @brief When a section begins. Capture.h describes the stages. */
	enum class Stage : std::uint8_t
	{
		AsPlayed,
		Contents,
		Window,
		Finish
	};

	/** @brief Whether a section changes the frames it runs in. */
	enum class Perturbs : std::uint8_t
	{
		No,
		Yes  // not in AsPlayed, whose sections show the frame as the player had it
	};

	struct Section
	{
		std::string name;  // the manifest's key for what concerns the whole section: a skip, a failure, a missed deadline
		Stage stage = Stage::Window;
		Perturbs perturbs = Perturbs::No;
		std::uint64_t maxBytes = 0;                  // of the files it writes through the core; a file past it is left out. 0: no limit
		std::chrono::milliseconds deadline{ 3000 };  // for Poll: from Begin in the stages before the window, from the window's end otherwise
		int order = 0;                               // within the stage, the lower first; equal ones in the order they registered
	};

	/** @brief The capture's folder on the disk. A cancelled capture's is deleted once nothing holds it, so nothing writes into it again. */
	struct FolderHold
	{
		const std::filesystem::path path;
		std::atomic<bool> cancelled{ false };

		explicit FolderHold(std::filesystem::path a_path) :
			path(std::move(a_path)) {}
		FolderHold(const FolderHold&) = delete;
		FolderHold& operator=(const FolderHold&) = delete;
		~FolderHold();
	};

	/** @brief A job's results, filled by the thread the job runs on and read by the core once it is done. */
	class Answer
	{
	public:
		Answer(std::string a_name, std::shared_ptr<const FolderHold> a_folder) :
			name(std::move(a_name)), folder(std::move(a_folder)) {}

		/** @brief A text file of the capture, noted under a_section, or under its own name. */
		void File(std::string a_file, std::string a_text, std::string a_section = {});
		/** @brief A line of the manifest. */
		void Note(std::string a_section, std::string a_state);
		/** @brief The capture was cancelled: the results go nowhere. */
		bool Cancelled() const { return folder->cancelled.load(std::memory_order_acquire); }
		/** @brief The last call, for an answer from Context::Expect. The core makes it for RunOn's jobs. */
		void Done() { done.store(true, std::memory_order_release); }
		/** @brief Whether the results may be read. Any thread. */
		bool IsDone() const { return done.load(std::memory_order_acquire); }

	private:
		friend struct Session;
		friend class Packager;

		struct TextFile
		{
			std::string file, text, section;
		};
		const std::string name;
		const std::shared_ptr<const FolderHold> folder;
		std::vector<TextFile> files;
		std::vector<std::pair<std::string, std::string>> notes;
		std::atomic<bool> done{ false };
	};

	struct Session;
	struct Running;

	/** @brief The capture, for a contributor's calls on the render thread. Valid during the call only. */
	class Context
	{
	public:
		Context(Session& a_session, Running& a_section, bool a_last = false) :
			session(a_session), section(a_section), last(a_last) {}

		std::uint32_t Id() const;
		/** @brief The window's length as asked for. */
		float Seconds() const;
		/** @brief The keys now. */
		Keys Now() const;
		/** @brief The window's first keys. Set from the Window stage on. */
		const Keys& Start() const;
		/** @brief The window's last keys. Set from End on. */
		const Keys& End() const;
		/** @brief Whether the window ended. */
		bool Ended() const;
		/** @brief In Poll: the deadline has passed. Settle with what there is and return true, or the section is noted as timed out and dropped. */
		bool LastPoll() const { return last; }

		/** @brief The capture's folder, which exists. */
		const std::filesystem::path& Folder() const;
		/** @brief A folder in it, made when needed, for code that writes its own files. */
		std::filesystem::path Folder(std::string_view a_name) const;
		/** @brief For code that writes into the folder after the contributor's call: keep it until the file is written. */
		std::shared_ptr<const void> Hold() const;

		/** @brief A line of the manifest: "ok", "skipped: <why>" or "failed: <why>". */
		void Note(std::string a_section, std::string a_state);

		/**
		 * @brief Runs a_job on a_thread. The section is done only when its jobs are. a_name is the manifest's key when the thread refuses
		 * the job, the job throws or it misses the section's deadline.
		 */
		void RunOn(Thread a_thread, std::string a_name, std::function<void(Answer&)> a_job);
		/** @brief The same for work that runs elsewhere already: its last act is Answer::Done. */
		std::shared_ptr<Answer> Expect(std::string a_name);

	private:
		Session& session;
		Running& section;
		const bool last;
	};

	/** @brief What a contributor's Write writes to. Packaging worker. */
	class Writer
	{
	public:
		virtual ~Writer() = default;
		virtual std::uint32_t Id() const = 0;
		/** @brief The window's first and last keys. */
		virtual const Keys& Start() const = 0;
		virtual const Keys& End() const = 0;
		virtual const std::filesystem::path& Folder() const = 0;
		/** @brief Writes a text file, redacted, and notes it under a_section, or under its own name. False when it was not written. */
		virtual bool Text(std::string_view a_file, std::string a_text, std::string_view a_section = {}) = 0;
		/** @brief Writes a file as it is. */
		virtual bool Binary(std::string_view a_file, std::string_view a_bytes, std::string_view a_section = {}) = 0;
		virtual void Note(std::string a_section, std::string a_state) = 0;
		/** @brief A value beside the manifest's own. */
		virtual void Manifest(std::string a_key, nlohmann::json a_value) = 0;
		/** @brief The capture was cancelled: whatever is written is deleted. */
		virtual bool Cancelled() const = 0;
	};

	class Contributor
	{
	public:
		virtual ~Contributor() = default;
		/** @brief Why this capture goes without the section, asked right before Begin. Empty: it runs. */
		virtual std::string Unavailable() const { return {}; }
		virtual void Begin(Context&) {}
		/**
		 * @brief Every Present from the one after Begin until it returns true. AsPlayed and Contents sections hold the window's start with
		 * it. From End on it is asked again and holds the packaging.
		 */
		virtual bool Poll(Context&) { return true; }
		/** @brief Every Present of the window, once begun. */
		virtual void Sample(Context&) {}
		/** @brief The window's end. Finish sections have none. */
		virtual void End(Context&) {}
		/** @brief The capture or the section stops here. Turns off whatever is on and drops what was taken. */
		virtual void Cancel() {}
		/** @brief Whether something the contributor turned on is on. */
		virtual bool Armed() const { return false; }
		/** @brief Packaging worker. */
		virtual void Write(Writer&) {}
	};

	/** @brief Install only, before the first Present. The registry is read-only after that. */
	void Register(Section a_section, std::unique_ptr<Contributor> a_contributor);

	/** @brief a_text with the user's profile path replaced by %USERPROFILE%, in each way a text file spells it. Any thread. */
	std::string Redact(std::string a_text);
}
