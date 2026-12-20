#pragma once
#include <mutex>


/** @brief Manages cached water placement instructions for all worldspaces and LOD levels. */
class WaterCache
{
private:
	struct RuntimeCache;

public:
	/** @brief Largest plausible worldspace extent in cells; plugins can set bounds far past any landscape. */
	static constexpr int32_t kMaxWorldspaceCells = 512;

	/** @brief Describes a single water tile placement with position, size, and water form data. */
	struct Instruction
	{
		union Form
		{
			uint32_t id;
			RE::TESWaterForm* ptr = nullptr;
		};

		uint32_t lodLevel{};
		Form form{};
		int32_t x{};
		int32_t y{};
		uint32_t size{};
		float waterHeight{};
	};

	/** @brief Instruction list for a LOD chunk, plus the runtime cache instance backing it so the caller can keep it alive. */
	struct InstructionResult
	{
		std::shared_ptr<RuntimeCache> cache;
		std::vector<Instruction>* instructions = nullptr;
	};

	/** @brief Thread-safe snapshot of asynchronous cache build progress. */
	struct BuildProgressSnapshot
	{
		uint32_t total{};
		uint32_t completed{};
		uint32_t failed{};
		uint32_t done{};
		bool active{};
		int64_t elapsedMs{};
	};

	/**
	 * @brief Sets the active worldspace and loads its runtime cache.
	 * @param worldSpace The worldspace to activate, or nullptr to clear.
	 * @return True if the worldspace cache was successfully activated.
	 */
	bool SetCurrentWorldSpace(const RE::TESWorldSpace* worldSpace);
	/**
	 * @brief Retrieves water placement instructions for a specific LOD chunk.
	 * @param worldSpace The worldspace to query.
	 * @param lodLevel The LOD level (0 = closest).
	 * @param x The chunk X coordinate.
	 * @param y The chunk Y coordinate.
	 * @return Result with a null instructions pointer if unavailable; otherwise the cache keeps the instructions alive for as long as the result is held.
	 */
	InstructionResult GetInstructions(const RE::TESWorldSpace* worldSpace, uint32_t lodLevel, uint32_t x, uint32_t y);

	/** @brief Generates precache height data for Tamriel using extended data sets. */
	static void GenerateTamrielPrecache();
	/** @brief Loads caches from disk, or generates them if not found. */
	bool LoadOrGenerateCaches();
	/** @brief Deletes existing caches, regenerates, and reloads them. */
	bool RegenerateCaches();
	/** @brief Generates disk caches for all valid worldspaces asynchronously. */
	bool GenerateCaches();

	/** @brief Returns whether an asynchronous cache build is currently running. */
	bool IsBuildRunning() const { return async.running.load(); }
	/** @brief Returns whether the last asynchronous cache build failed. */
	bool HasBuildFailed() const { return async.failed.load(); }
	/** @brief Returns a thread-safe snapshot of the current build progress. */
	BuildProgressSnapshot GetBuildProgressSnapshot() const { return buildProgress.Snapshot(); }

private:
	struct WorldSpaceHeader
	{
		struct MinMax
		{
			int32_t minX{};
			int32_t minY{};
			int32_t maxX{};
			int32_t maxY{};
		};

		uint32_t label = Util::FCC("WTCH");
		int32_t width{};
		int32_t height{};
		MinMax bounds{};
		int32_t dataCount{};
	};

	struct Heights
	{
		float land = FLT_MAX;
		float water = FLT_MAX;
	};

	struct CellData
	{
		Heights heights{};
		RE::FormID formID{};
		RE::TESWaterForm* form = nullptr;
	};

	// Precache contains height data generated with sheson's extended Tamriel data set
	struct PreCache
	{
		WorldSpaceHeader header;
		// Cell XY map
		std::vector<Heights> heights;
	};

	// Per WorldSpace DiskCache that contains a list of instructions for water placement for all LOD levels in series
	struct DiskCache
	{
		WorldSpaceHeader header;
		std::vector<Instruction> instructions;
	};

	// Per WorldSpace RuntimeCache that is the disk cache processed into a runtime optimised format with fast lookups
	struct RuntimeCache
	{
		WorldSpaceHeader header;
		// LODLevel -> LODChunk -> Instructions
		std::vector<std::vector<std::vector<Instruction>>> instructions;

		std::vector<Instruction>* GetInstructions(int32_t lodLevel, int32_t x, int32_t y);
	};

	struct AsyncBuild
	{
		// The world spaces' jobs not finished yet, plus one the dispatch holds: the last to finish loads the caches.
		std::atomic<uint32_t> remaining{ 0 };
		std::atomic<bool> running{ false };
		std::atomic<bool> failed{ false };
	};

	struct BuildProgress
	{
		std::atomic<uint32_t> total{ 0 };
		std::atomic<uint32_t> completed{ 0 };
		std::atomic<uint32_t> failed{ 0 };
		std::atomic<bool> active{ false };
		std::chrono::steady_clock::time_point t0{};

		void Start(uint32_t tot)
		{
			total.store(tot, std::memory_order_relaxed);
			completed.store(0, std::memory_order_relaxed);
			failed.store(0, std::memory_order_relaxed);
			t0 = std::chrono::steady_clock::now();
			active.store(true, std::memory_order_relaxed);
		}

		void Done(bool ok)
		{
			if (ok)
				completed.fetch_add(1, std::memory_order_relaxed);
			else
				failed.fetch_add(1, std::memory_order_relaxed);
		}

		void Stop() { active.store(false, std::memory_order_relaxed); }

		uint32_t DoneCount() const
		{
			return completed.load(std::memory_order_relaxed) + failed.load(std::memory_order_relaxed);
		}

		int64_t ElapsedMs() const
		{
			return duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
		}

		BuildProgressSnapshot Snapshot() const
		{
			BuildProgressSnapshot s;
			s.total = total.load(std::memory_order_relaxed);
			s.completed = completed.load(std::memory_order_relaxed);
			s.failed = failed.load(std::memory_order_relaxed);
			s.done = s.completed + s.failed;
			s.active = active.load(std::memory_order_relaxed);
			s.elapsedMs = duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
			return s;
		}
	};

	BuildProgress buildProgress;

	using CacheMap = std::unordered_map<std::string, std::shared_ptr<RuntimeCache>>;

	std::atomic<std::shared_ptr<const CacheMap>> cacheMap{ std::make_shared<CacheMap>() };

	// Guards currentCache/currentWorldSpace against concurrent terrain-streaming and cache-reload threads.
	std::mutex currentCacheMutex;
	std::shared_ptr<RuntimeCache> currentCache;
	std::string currentWorldSpace;

	AsyncBuild async;

	/** @brief Same as SetCurrentWorldSpace, but assumes currentCacheMutex is already held. */
	bool SetCurrentWorldSpaceLocked(const RE::TESWorldSpace* worldSpace);

	bool LoadCaches();
	/** @brief A build job ended (or the dispatch did): the last one loads the caches and ends the build. */
	void FinishBuildJob();

	static void BuildPreCache(RE::TESWorldSpace* worldSpace, PreCache& cache);
	static bool BuildDiskCache(RE::TESWorldSpace* worldSpace, DiskCache& diskCache);
	static void GenerateInstructions(int32_t lodLevel, DiskCache& diskCache, const std::vector<CellData>& cellData, int32_t& instructionCount);
	static bool TryBuildRuntimeCache(const DiskCache& diskCache, RuntimeCache& cache);
	static std::vector<RE::TESWorldSpace*> GetValidWorldSpaces();
	static void GetLODCoords(int32_t lodLevel, int32_t x, int32_t y, int32_t& outX, int32_t& outY);

	static bool TryGetCellData(RE::TESWorldSpace* worldSpace, RE::TESFileArray* files, int32_t x, int32_t y, RE::FormID& outFormID, float& outWaterHeight, float& outLandHeight, bool resolveFormID);
	static void ReadWaterData(RE::TESFile* file, float& waterHeight, RE::FormID& formID);
	static void ReadMinLandHeightData(RE::TESFile* file, float& minHeight);

	template <class T>
	static bool TryWriteCacheToFile(const std::string& name, const WorldSpaceHeader& header, const std::vector<T>& vec);

	template <class T>
	static bool TryReadCacheFromFile(const std::string& name, WorldSpaceHeader& header, std::vector<T>& vec);
};