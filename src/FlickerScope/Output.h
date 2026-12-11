#pragma once

// FlickerScope's worker: one thread per instance that decodes readbacks, runs the gates and writes the instance's folder.
// The render thread only queues. Not in Release builds.

#if !defined(CS_RELEASE_PROFILE)

#	include "FlickerScope/Core.h"

#	include <atomic>
#	include <chrono>
#	include <condition_variable>
#	include <cstdint>
#	include <deque>
#	include <filesystem>
#	include <fstream>
#	include <map>
#	include <mutex>
#	include <string>
#	include <thread>
#	include <vector>

namespace FlickerScope
{
	/** @brief What a finished instance reports. */
	struct OutputStats
	{
		std::uint64_t readbacks = 0;
		std::uint64_t bytes = 0;  // header and item bytes read
		std::uint64_t maxBytes = 0;
		std::map<std::string, std::uint64_t> events;  // by kind
		Core::Counters gates;
	};

	class Output
	{
	public:
		struct Options
		{
			std::filesystem::path directory;
			std::string name;
			Core::Layout layout;
			Core::Tuning tuning;
			std::uint32_t capacity = 0;
			bool fingerprint = true;
			bool dumpFeatures = false;
		};

		explicit Output(Options a_options);
		~Output();
		Output(const Output&) = delete;
		Output& operator=(const Output&) = delete;

		/** @brief Any thread. One readback: the frame's identity and its header and items. */
		void Push(const Core::FrameIds& a_ids, std::vector<std::uint32_t> a_words);

		/** @brief Any thread. One injected.jsonl line. */
		void PushInjected(std::string a_line);

		/** @brief Finishes the queue, writes summary.json and joins. */
		void Finish(const std::string& a_descJson);

		OutputStats Stats() const;
		const std::filesystem::path& Directory() const { return options.directory; }

	private:
		struct Item
		{
			Core::FrameIds ids;
			std::vector<std::uint32_t> words;
			std::string injected;  // set for an injected line instead
		};

		void Run();
		void Handle(Item& a_item);
		/** @brief Writes and logs the gates' events, and takes their counts. */
		void Emit(const std::vector<Core::Event>& a_found);

		Options options;
		Core::Gates gates;
		std::ofstream events, fingerprint, features, injected;
		mutable std::mutex lock;
		std::condition_variable wake;
		std::deque<Item> queue;
		bool stopping = false;
		OutputStats stats;
		std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		std::thread thread;
	};
}

#endif
