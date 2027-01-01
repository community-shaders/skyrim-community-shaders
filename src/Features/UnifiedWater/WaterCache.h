#pragma once
#include <mutex>

/** @brief Manages cached water placement instructions for all worldspaces and LOD levels. */
class WaterCache
{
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

	/** @brief For the overlay, which the loading screen draws while the main thread builds. */
	struct Progress
	{
		std::atomic<uint32_t> total{ 0 };  // 0 while no build runs
		std::atomic<uint32_t> done{ 0 };
		std::atomic<uint32_t> failed{ 0 };  // of the last build
	};

	/** @brief Any thread. The tiles of the LOD chunk that starts at cell x, y, or null if it has none. */
	std::shared_ptr<const std::vector<Instruction>> GetInstructions(RE::TESWorldSpace* worldSpace, uint32_t lodLevel, int32_t x, int32_t y) const;

	/** @brief Main thread. Loads each worldspace's file, and first builds those that are missing or weren't made for identity: the files name water by
	 * form ID, so they only fit the load order they were built with. False if one could not be built. */
	bool Load(uint64_t identity);
	/** @brief Any thread. The next start builds the caches again. */
	static void RemoveFiles();

	/** @brief Main thread, before the game frees its forms, which the caches point to. */
	void DropForms();

	const Progress& GetProgress() const { return progress; }

	/** @brief Main thread, after the build at the game's start. The engine keeps a copy of a plugin file for each thread that read it, with a
	 * buffer as large as the file; this gives them ordinary buffers. */
	void ShrinkPluginCopies();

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

	/** @brief Of a .wc file. A new label makes files of an older layout count as missing. */
	struct CacheHeader
	{
		uint32_t label = Util::FCC("WTC2");
		int32_t dataCount{};
		uint64_t identity{};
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

	/** @brief The instructions of each LOD chunk with water, by ChunkKey. */
	using Chunks = ankerl::unordered_dense::map<std::uint64_t, std::vector<Instruction>>;
	/** @brief By worldspace. */
	using Worlds = ankerl::unordered_dense::map<RE::FormID, Chunks>;

	Progress progress;

	/** @brief Never null. Replaced as a whole. */
	std::atomic<std::shared_ptr<const Worlds>> worlds{ std::make_shared<const Worlds>() };

	// Each job adds its thread's copy at its end.
	std::mutex pluginCopiesMutex;
	ankerl::unordered_dense::set<RE::TESFile*> pluginCopies;

	/** @brief Writes a file for each worldspace, in jobs, and waits for them. */
	void Build(const std::vector<RE::TESWorldSpace*>& worldSpaces, uint64_t identity);

	using PluginCopies = ankerl::unordered_dense::set<RE::TESFile*>;
	void BuildDiskCache(RE::TESWorldSpace* worldSpace, DiskCache& diskCache);
	static void GenerateInstructions(int32_t lodLevel, DiskCache& diskCache, const std::vector<CellData>& cellData, int32_t& instructionCount);
	static Chunks ChunksOf(const std::vector<Instruction>& instructions);
	static std::vector<RE::TESWorldSpace*> GetValidWorldSpaces();
	static void GetLODCoords(int32_t lodLevel, int32_t x, int32_t y, int32_t& outX, int32_t& outY);

	static bool TryGetCellData(RE::TESWorldSpace* worldSpace, RE::TESFileArray* files, int32_t x, int32_t y, RE::FormID& outFormID, float& outWaterHeight, float& outLandHeight, PluginCopies& copies);
	static void ReadWaterData(RE::TESFile* file, float& waterHeight, RE::FormID& formID);
	static void ReadMinLandHeightData(RE::TESFile* file, float& minHeight);

	static std::string FileName(const RE::TESWorldSpace* worldSpace);
	static void TryWriteCacheToFile(const std::string& name, const CacheHeader& header, const std::vector<Instruction>& vec);

	template <class Header, class T>
	static bool TryReadCacheFromFile(const std::string& name, Header& header, std::vector<T>& vec);
};