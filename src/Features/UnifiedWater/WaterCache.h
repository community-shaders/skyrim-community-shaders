#pragma once
#include <mutex>

/** @brief The water of every worldspace's cells, cached on disk, and the tiles that show it in a LOD chunk. */
class WaterCache
{
public:
	/** @brief Largest plausible worldspace extent in cells; plugins can set bounds far past any landscape. */
	static constexpr int32_t kMaxWorldspaceCells = 512;

	/** @brief A square water tile: its south-west cell and its size in cells. */
	struct Instruction
	{
		RE::TESWaterForm* form = nullptr;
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

	/** @brief Any thread. The tiles of the LOD chunk whose south-west cell is x, y; none if it has no water. A worldspace's LOD settings can start
	 * its chunks at any cell, so only the chunk itself says which cells it covers. */
	std::vector<Instruction> GetInstructions(RE::TESWorldSpace* worldSpace, uint32_t lodLevel, int32_t x, int32_t y) const;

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

	struct Bounds
	{
		int32_t minX{};
		int32_t minY{};
		int32_t width{};
		int32_t height{};

		bool Valid() const { return width > 0 && height > 0 && width <= kMaxWorldspaceCells && height <= kMaxWorldspaceCells; }
		/** @brief Whether cellCount is that of these bounds. A worldspace with unusable bounds has an empty file, with a size of 0. */
		bool Holds(size_t cellCount) const { return Valid() ? cellCount == static_cast<size_t>(width) * height : !cellCount && !width && !height; }
	};

	/** @brief Of a .wc file. A new label makes files of an older layout count as missing. */
	struct CacheHeader
	{
		uint32_t label = Util::FCC("WTC3");
		int32_t dataCount{};
		uint64_t identity{};
		Bounds bounds{};
	};

	struct Heights
	{
		float land = FLT_MAX;
		float water = FLT_MAX;
	};

	/** @brief A cell in a .wc file. Without water, the form ID is 0. */
	struct DiskCell
	{
		RE::FormID formID{};
		float waterHeight{};
	};

	struct Cell
	{
		RE::TESWaterForm* form = nullptr;
		float waterHeight{};
	};

	// Precache contains height data generated with sheson's extended Tamriel data set
	struct PreCache
	{
		WorldSpaceHeader header;
		// Cell XY map
		std::vector<Heights> heights;
	};

	/** @brief The cells row by row from the south-west one. */
	struct World
	{
		Bounds bounds;
		std::vector<Cell> cells;
	};
	/** @brief By worldspace. */
	using Worlds = ankerl::unordered_dense::map<RE::FormID, World>;

	Progress progress;

	/** @brief Never null. Replaced as a whole. */
	std::atomic<std::shared_ptr<const Worlds>> worlds{ std::make_shared<const Worlds>() };

	// Each job adds its thread's copy at its end.
	std::mutex pluginCopiesMutex;
	ankerl::unordered_dense::set<RE::TESFile*> pluginCopies;

	/** @brief Writes a file for each worldspace, in jobs, and waits for them. */
	void Build(const std::vector<RE::TESWorldSpace*>& worldSpaces, uint64_t identity);

	using PluginCopies = ankerl::unordered_dense::set<RE::TESFile*>;
	/** @brief The cells of worldSpace from its plugins, and their bounds; empty if it has no usable bounds. */
	std::vector<DiskCell> ReadCells(RE::TESWorldSpace* worldSpace, Bounds& bounds);
	static std::vector<Cell> Resolve(const std::vector<DiskCell>& diskCells);
	static std::vector<RE::TESWorldSpace*> GetValidWorldSpaces();

	/** @brief The records that the plugins have for a cell. */
	enum class CellRecords
	{
		kNone,
		/** Without landscape, the game and the LOD have flat ground there at the worldspace's default land height. */
		kCell,
		kCellAndLand
	};

	static CellRecords ReadCellRecords(RE::TESWorldSpace* worldSpace, RE::TESFileArray* files, int32_t x, int32_t y, RE::FormID& outFormID, float& outWaterHeight, float& outLandHeight, PluginCopies& copies);
	static void ReadWaterData(RE::TESFile* file, float& waterHeight, RE::FormID& formID);
	static void ReadMinLandHeightData(RE::TESFile* file, float& minHeight);

	static std::string FileName(const RE::TESWorldSpace* worldSpace);
	static void TryWriteCacheToFile(const std::string& name, const CacheHeader& header, const std::vector<DiskCell>& vec);

	template <class Header, class T>
	static bool TryReadCacheFromFile(const std::string& name, Header& header, std::vector<T>& vec);
};