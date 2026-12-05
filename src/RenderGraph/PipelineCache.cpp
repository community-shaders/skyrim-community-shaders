// The render graph device's on-disk pipeline cache: its file and its saves.
#include "RenderGraph/PipelineCache.h"

#include "RenderGraph/Async/Lanes.h"
#include "Utils/Switches.h"
#include "Utils/SharedShaderStore.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>

namespace RenderGraph::PipelineCache
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		// Pipelines come in bursts after a load, so a save waits until a burst has gone quiet for this long.
		constexpr auto kQuiet = std::chrono::seconds(5);
		// A long burst still saves this often, so a game ended during a cold startup step keeps what it built. A cold AMD start
		// builds for minutes with a pipeline every few hundred milliseconds, which never goes quiet.
		constexpr auto kBurstSave = std::chrono::seconds(30);

		std::atomic<bool> saving{ false };
		std::atomic<bool> saveAsked{ false };  // RequestSave: the next tick saves without the quiet wait
		std::atomic<bool> ticking{ false };    // a Tick found the cache on: it serves RequestSave
		// Changes: pipelines the cache missed plus the pipeline binary store's changes (entries added or first used), the two
		// things a save writes.
		std::uint64_t savedChanges = 0;  // changes at the last save
		std::uint64_t lastChanges = 0;   // changes at the last tick
		Clock::time_point lastAdded{};
		Clock::time_point firstUnsaved{};  // the first change after the last save; zero while nothing is unsaved
		bool reported = false;

		const char* LoadName(rhi::PipelineCacheLoadResult a_load)
		{
			switch (a_load) {
			case rhi::PipelineCacheLoadResult::Off: return "off";
			case rhi::PipelineCacheLoadResult::Empty: return "no file yet";
			case rhi::PipelineCacheLoadResult::Loaded: return "loaded";
			case rhi::PipelineCacheLoadResult::Stale: return "for another device or driver, replaced";
			case rhi::PipelineCacheLoadResult::Corrupt: return "damaged, replaced";
			case rhi::PipelineCacheLoadResult::Unsupported: return "not supported";
			}
			return "?";
		}

		// The driver's creation time so far, for the log.
		std::string DriverTime(const rhi::PipelineCacheStats& a_stats)
		{
			const auto ms = [](std::uint64_t a_ns) { return static_cast<double>(a_ns) / 1e6; };
			const auto each = [&](std::uint64_t a_ns, std::uint64_t a_count) { return a_count ? ms(a_ns) / static_cast<double>(a_count) : 0.0; };
			return fmt::format("driver time {:.0f} ms served ({:.2f} ms each), {:.0f} ms built ({:.2f} ms each), slowest {:.1f} ms", ms(a_stats.hitNanoseconds),
				each(a_stats.hitNanoseconds, a_stats.hits), ms(a_stats.missNanoseconds), each(a_stats.missNanoseconds, a_stats.misses),
				ms(a_stats.slowestNanoseconds));
		}

		std::uint64_t Changes(const rhi::PipelineCacheStats& a_stats)
		{
			return a_stats.misses + a_stats.binaryChanges;
		}
	}

	std::string PathFor(rhi::Backend a_backend)
	{
		if (Switches::Off("CS_ORG_PIPELINE_CACHE"))
			return {};
		const auto folder = std::filesystem::path(L"Data/ShaderCache") / Util::kShaderStoreDirName;
		std::error_code ec;
		std::filesystem::create_directories(folder, ec);
		return (folder / (a_backend == rhi::Backend::D3D12 ? "pipelines-d3d12.bin" : "pipelines-vulkan.bin")).string();
	}

	void Tick(const std::shared_ptr<rhi::DevicePtr>& a_device)
	{
		if (!a_device || !*a_device)
			return;
		rhi::PipelineCacheStats stats{};
		if ((*a_device)->GetPipelineCacheStats(stats) != rhi::Result::Ok || stats.load == rhi::PipelineCacheLoadResult::Off ||
			stats.load == rhi::PipelineCacheLoadResult::Unsupported)
			return;
		ticking.store(true, std::memory_order_relaxed);
		const auto now = Clock::now();
		if (!reported) {
			reported = true;
			logger::info("[ORG] pipeline cache: {} ({} KB read); pipeline binaries: {} ({} entries, {} KB read)", LoadName(stats.load), stats.loadedBytes >> 10,
				LoadName(stats.binaryLoad), stats.binaryEntries, stats.binaryLoadedBytes >> 10);
			// A file over its cap keeps pipelines no build uses any more. This start builds without it, through the driver's own cache,
			// and its first save replaces the file with what this session made.
			if (stats.skippedBytes)
				logger::info("[ORG] pipeline cache: the file ({} MB) is over its size cap and was not read; pipelines are built without it this start, "
							 "and the next save replaces it with this session's pipelines",
					stats.skippedBytes >> 20);
		}
		const bool asked = saveAsked.load();
		const std::uint64_t changes = Changes(stats);
		if (changes != savedChanges && firstUnsaved == Clock::time_point{})
			firstUnsaved = now;
		const bool burstDue = firstUnsaved != Clock::time_point{} && now - firstUnsaved >= kBurstSave;
		if (changes != lastChanges) {
			lastChanges = changes;
			lastAdded = now;
			if (!asked && !burstDue)
				return;
		}
		if (changes == savedChanges) {
			// Nothing new to save. A save asked for after a precompile still reports what the cache served.
			if (saveAsked.exchange(false))
				logger::info("[ORG] pipeline cache: nothing new to save; {} pipelines served from it and {} built so far; {}", stats.hits, stats.misses,
					DriverTime(stats));
			return;
		}
		if ((!asked && !burstDue && now - lastAdded < kQuiet) || saving.exchange(true))
			return;
		saveAsked.store(false);
		savedChanges = changes;
		firstUnsaved = {};
		// The driver's serialization and the file write: the blocking lane.
		const bool posted = Frame::Detach(Frame::Executor::Streaming, "pipeline cache save", [device = a_device, hits = stats.hits, misses = stats.misses, unchanged = stats.unchangedSaves] {
			const auto result = (*device)->SavePipelineCache();
			rhi::PipelineCacheStats after{};
			(void)(*device)->GetPipelineCacheStats(after);
			// The driver may keep none of the pipelines built since: its data is then what the file holds, and the file is left alone.
			const char* outcome = result != rhi::Result::Ok ? "failed" : after.unchangedSaves != unchanged ? "unchanged, not written" : "ok";
			logger::info("[ORG] pipeline cache saved ({}): {} KB, {} pipelines served from it and {} built so far; {}", outcome,
				(after.savedBytes ? after.savedBytes : after.loadedBytes) >> 10, hits, misses, DriverTime(after));
			if (after.binaryLoad != rhi::PipelineCacheLoadResult::Off && after.binaryLoad != rhi::PipelineCacheLoadResult::Unsupported)
				logger::info("[ORG] pipeline binaries: {} KB, {} entries ({} added this session, {} left out as unused), {} pipelines made from them and {} built",
					after.binarySavedBytes >> 10, after.binaryEntries, after.binaryStored, after.binaryPruned, after.binaryHits, after.binaryMisses);
			saving.store(false);
			saving.notify_all();
		});
		if (!posted) {
			logger::warn("[ORG] the scheduler refused the pipeline cache save");
			saving.store(false);
			saving.notify_all();
		}
	}

	void RequestSave()
	{
		saveAsked.store(true);
	}

	bool SavePending()
	{
		return saving.load() || (saveAsked.load() && ticking.load(std::memory_order_relaxed));
	}

	void WaitForSave()
	{
		const auto until = Clock::now() + std::chrono::seconds(2);
		while (saving.load() && Clock::now() < until)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
}
