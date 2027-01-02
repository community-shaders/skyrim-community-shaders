// Nothing else starts a BasicTelemetry session, so the graph's scopes record nothing without this.

#include "TelemetryProfile.h"
#include "Utils/Zones.h"

#include <BasicTelemetry/Telemetry.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace DCLF::Diagnostics
{
	namespace
	{
		std::unique_ptr<basic_telemetry::Session> session;
		std::filesystem::path telemetryDirectory;

		/** @brief Closes a_file. False when any of its writes failed. */
		bool Finish(std::ofstream& a_file)
		{
			a_file.close();
			return !a_file.fail();
		}

		bool WriteStalls(const basic_telemetry::SessionSnapshot& a_snapshot, const std::filesystem::path& a_dir)
		{
			std::unordered_map<basic_telemetry::StableId, std::string> names;
			for (const auto& definition : a_snapshot.scopeDefinitions)
				names[definition.id] = definition.name;
			std::ofstream stalls(a_dir / "capture.stalls.csv");
			stalls << "thread,scope,start_ns,inclusive_ns,cpu_ns,off_cpu_ns\n";
			for (const auto& event : a_snapshot.events)
				stalls << event.threadId << ",\"" << names[event.scopeId] << "\"," << event.startNs << ','
				       << event.inclusiveNs << ',' << event.threadCpuNs << ',' << event.nonRunningNs << '\n';
			if (a_snapshot.droppedEvents || a_snapshot.droppedContendedScopeSamples)
				logger::warn("[DCLF] telemetry: dropped {} stall events and {} contended scope samples", a_snapshot.droppedEvents, a_snapshot.droppedContendedScopeSamples);
			return Finish(stalls);
		}

		bool WriteThreads(std::vector<basic_telemetry::TallyRow> rows, const std::filesystem::path& a_dir)
		{
			std::ranges::sort(rows, [](const auto& a, const auto& b) { return a.threadId != b.threadId ? a.threadId < b.threadId : a.totalNs > b.totalNs; });
			std::ofstream out(a_dir / "capture.threads.csv");
			out << "thread_id,thread,scope,count,total_ns,max_ns,top_level_ns\n";
			for (const auto& row : rows)
				out << row.threadId << ",\"" << row.thread << "\",\"" << row.scope << "\"," << row.count << ',' << row.totalNs << ',' << row.maxNs << ','
				    << row.topLevelNs << '\n';
			return Finish(out);
		}
	}

	std::function<bool()> EndTelemetry()
	{
		if (!session)
			return [] { return true; };
		basic_telemetry::talliesRecording.store(false, std::memory_order_relaxed);
		auto snapshot = session->Snapshot();
		session.reset();
		return [snapshot = std::move(snapshot), tallies = basic_telemetry::TakeTallies(), directory = telemetryDirectory] {
			std::error_code error;
			std::filesystem::create_directories(directory, error);
			const bool stalls = WriteStalls(snapshot, directory), threads = WriteThreads(tallies, directory);
			if (stalls && threads)
				return true;
			logger::error("[DCLF] telemetry: its files could not be written{}{}", error ? ": " : "", error ? error.message() : std::string());
			return false;
		};
	}

	void StartTelemetry(const std::filesystem::path& a_directory)
	{
		(void)EndTelemetry();
		telemetryDirectory = a_directory;
		basic_telemetry::SessionConfig config;
		config.mode = basic_telemetry::CaptureMode::Summary;
		config.measureThreadCpuTime = true;
		config.retainStallEvents = true;
		config.stallEventThresholdNs = 2'000'000;
		config.stallEventsCountBusyTime = true;
		session = std::make_unique<basic_telemetry::Session>(std::move(config));
		basic_telemetry::ResetTallies();
		basic_telemetry::talliesRecording.store(true, std::memory_order_relaxed);
	}
}
