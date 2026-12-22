#pragma once

// What the capture's core needs of the program it runs in.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace Diagnostics::Capture
{
	/** @brief The keys rows and files name, so that sections can be joined. */
	struct Keys
	{
		std::uint32_t frame = 0;        // the scene's step, or the Presents counted without one
		std::uint64_t renderFrame = 0;  // the frame number the render graph files its epochs under
		std::uint64_t snapshot = 0;     // the game snapshot the frame draws
		std::int64_t qpc = 0;           // QueryPerformanceCounter
	};

	/** @brief The threads a section can have work run on. */
	enum class Thread : std::uint8_t
	{
		Render,     // where the capture runs
		Game,       // the only one that may read engine memory
		SceneLane,  // the scene renderer's scene work
		Worker,     // blocking work: files, long walks, driver calls
		Count
	};

	/** @brief How grave a line of the core's is. */
	enum class Severity : std::uint8_t
	{
		Info,
		Error
	};

	/** @brief The host's functions. Those without a default must be set. */
	struct Host
	{
		/** @brief Where the captures go. Empty: none can be taken. Render thread. */
		std::function<std::filesystem::path()> folder;
		/** @brief The keys now. Render thread. */
		std::function<Keys()> keys;
		/** @brief Whether a menu covers the frame. Render thread. */
		std::function<bool()> menuOpen;
		/** @brief One line for the log. Any thread. */
		std::function<void(Severity, std::string_view)> log;
		/**
		 * @brief Copies every line logged from now on into a_file, until the returned function is called. It throws when it cannot.
		 * Render thread.
		 */
		std::function<std::function<void()>(const std::filesystem::path& a_file)> copyLog;
		/** @brief A finished zip the player asked for from the menu. Worker. */
		std::function<void(const std::filesystem::path& a_zip)> deliver = [](const std::filesystem::path&) {};
		/** @brief A capture's result: its zip, or its folder with the reason. Render thread. */
		std::function<void(const std::filesystem::path& a_result, const std::string& a_error)> written = [](const std::filesystem::path&, const std::string&) {};
	};

	/** @brief Install only, before the first Present. */
	void SetHost(Host a_host);

	/** @brief Runs a job on one of the threads later. False when it will not run. Render thread. */
	using Post = std::function<bool(std::string_view a_name, std::function<void()> a_job)>;

	/** @brief Install only. How a_thread is reached. A thread nobody named refuses its jobs. Thread::Worker is needed for any capture. */
	void SetThread(Thread a_thread, Post a_post);
}
