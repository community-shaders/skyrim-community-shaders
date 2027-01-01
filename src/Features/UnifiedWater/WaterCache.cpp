#include "WaterCache.h"
#include "Snapshot/EngineReads.h"

#include <bit>
#include <cmath>
#include <latch>

#include "RenderGraph/Async/Lanes.h"
#include "Utils/GameThread.h"
#include "Utils/WinApi.h"

namespace
{
	// Far beyond normal terrain heights, but below sentinel/garbage values
	constexpr float kMaxValidCellHeight = 50000.0f;

	bool IsValidCellHeight(const float height)
	{
		// Cell records may use sentinel or garbage heights for absent water data
		return std::isfinite(height) &&
		       height != FLT_MIN &&
		       height != FLT_MAX &&
		       std::fabs(height) < kMaxValidCellHeight;
	}

	RE::TESWaterForm* LookupWaterForm(const RE::FormID formID)
	{
		if (!formID)
			return nullptr;

		auto* form = RE::TESWaterForm::LookupByID<RE::TESWaterForm>(formID);
		if (!form || form->formType != RE::FormType::Water)
			return nullptr;

		return form;
	}

	/** @brief The worldspace whose water a_worldSpace shows. */
	RE::TESWorldSpace* WaterParent(RE::TESWorldSpace* a_worldSpace)
	{
		while (a_worldSpace->parentWorld && a_worldSpace->parentUseFlags.all(RE::TESWorldSpace::ParentUseFlag::kUseWaterData))
			a_worldSpace = a_worldSpace->parentWorld;
		return a_worldSpace;
	}

	/** @brief The chunk of a_lodLevel cells a side that holds a cell. */
	std::uint64_t ChunkKey(const uint32_t a_lodLevel, const int32_t a_x, const int32_t a_y)
	{
		// The levels are powers of two, so the shift rounds down for cells below zero too.
		const auto shift = std::countr_zero(a_lodLevel);
		const auto x = static_cast<std::uint16_t>(a_x >> shift);
		const auto y = static_cast<std::uint16_t>(a_y >> shift);
		return static_cast<std::uint64_t>(a_lodLevel) << 32 | static_cast<std::uint32_t>(x) << 16 | y;
	}
}

std::shared_ptr<const std::vector<WaterCache::Instruction>> WaterCache::GetInstructions(RE::TESWorldSpace* worldSpace, const uint32_t lodLevel, const int32_t x, const int32_t y) const
{
	if (!std::has_single_bit(lodLevel))
		return nullptr;
	const auto loaded = worlds.load(std::memory_order_acquire);
	const auto world = loaded->find(WaterParent(worldSpace)->GetFormID());
	if (world == loaded->end())
		return nullptr;
	const auto chunk = world->second.find(ChunkKey(lodLevel, x, y));
	if (chunk == world->second.end())
		return nullptr;
	return { loaded, &chunk->second };
}

bool WaterCache::Load(const uint64_t identity)
{
	logger::info("[Unified Water] Step: Loading worldspace caches. If the game hangs here: a cache file in the water cache folder can't be read");
	const auto t0 = std::chrono::steady_clock::now();

	const auto worldSpaces = GetValidWorldSpaces();
	auto loaded = std::make_shared<Worlds>();
	// The worldspaces of a_worldSpaces without a file for this identity.
	const auto load = [&](const std::vector<RE::TESWorldSpace*>& a_worldSpaces) {
		std::vector<RE::TESWorldSpace*> missing;
		for (auto* worldSpace : a_worldSpaces) {
			CacheHeader header;
			std::vector<Instruction> instructions;
			if (TryReadCacheFromFile(FileName(worldSpace), header, instructions) && header.identity == identity)
				loaded->emplace(worldSpace->GetFormID(), ChunksOf(instructions));
			else
				missing.push_back(worldSpace);
		}
		return missing;
	};

	progress.failed = 0;
	if (const auto missing = load(worldSpaces); !missing.empty()) {
		logger::info("[Unified Water] [Cache] {} of {} caches are missing or of another load order or version", missing.size(), worldSpaces.size());
		Build(missing, identity);
		const auto failed = load(missing);
		for (const auto* worldSpace : failed)
			logger::error("[Unified Water] [Cache] {} generation failed", worldSpace->GetFormEditorID());
		progress.failed = static_cast<uint32_t>(failed.size());
	}

	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
	logger::info("[Unified Water] [Cache] {} of {} caches loaded in {} ms", loaded->size(), worldSpaces.size(), ms);
	worlds.store(std::move(loaded), std::memory_order_release);
	return progress.failed == 0;
}

void WaterCache::RemoveFiles()
{
	namespace fs = std::filesystem;
	std::error_code ec;
	for (const auto& entry : fs::directory_iterator(Util::PathHelpers::GetUnifiedWaterCachePath(), ec)) {
		if (entry.path().extension() != ".wc")
			continue;
		std::error_code rec;
		fs::remove(entry.path(), rec);
		if (rec)
			logger::warn("[Unified Water] [Cache] Failed to remove '{}': {}", entry.path().string(), rec.message());
	}
}

void WaterCache::DropForms()
{
	worlds.store(std::make_shared<const Worlds>(), std::memory_order_release);
}

void WaterCache::Build(const std::vector<RE::TESWorldSpace*>& worldSpaces, const uint64_t identity)
{
	std::error_code ec;
	std::filesystem::create_directories(Util::PathHelpers::GetUnifiedWaterCachePath(), ec);
	if (ec)
		logger::error("[Unified Water] [Cache] Failed to ensure output directory: {}", ec.message());

	logger::info("[Unified Water] Step: Building {} worldspace caches. If the game hangs here: the worldspace with a 'Building disk cache' line but no 'Cache generated' line is stuck; check the plugins that edit it", worldSpaces.size());

	progress.done = 0;
	progress.total = static_cast<uint32_t>(worldSpaces.size());

	std::latch jobs(static_cast<std::ptrdiff_t>(worldSpaces.size()));
	for (auto* worldSpace : worldSpaces) {
		// The game waits for these jobs, so they take every worker.
		const bool posted = RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Preparation, "water cache build", [this, worldSpace, identity, &jobs] {
			DiskCache cache = {};
			BuildDiskCache(worldSpace, cache);
			TryWriteCacheToFile(FileName(worldSpace), CacheHeader{ .dataCount = cache.header.dataCount, .identity = identity }, cache.instructions);
			++progress.done;
			jobs.count_down();
		});
		if (!posted)
			jobs.count_down();
	}
	jobs.wait();
	progress.total = 0;
}

void WaterCache::BuildDiskCache(RE::TESWorldSpace* worldSpace, DiskCache& diskCache)
{
	const auto t0 = std::chrono::steady_clock::now();

	diskCache.header = {};
	diskCache.instructions = {};
	auto& hdr = diskCache.header;
	auto& [minX, minY, maxX, maxY] = diskCache.header.bounds;

	const auto editorID = worldSpace->editorID;

	bool hasPrecache = false;
	PreCache preCache;

	const auto wsMin = worldSpace->minimumCoords;
	const auto wsMax = worldSpace->maximumCoords;

	if (editorID == "Tamriel") {
		if (TryReadCacheFromFile("Tamriel_precache.wpc", preCache.header, preCache.heights)) {
			diskCache.header = preCache.header;
			hasPrecache = true;
		} else {
			logger::warn("[Unified Water] [Cache] Tamriel: Failed to load precache, falling back to generation");
			Util::WorldToCell(wsMin, minX, minY);
			Util::WorldToCell(wsMax, maxX, maxY);
			maxX -= 1;
			maxY -= 1;
			hdr.width = maxX - minX + 1;
			hdr.height = maxY - minY + 1;
			hdr.dataCount = 0;
		}
	} else {
		Util::WorldToCell(wsMin, minX, minY);
		Util::WorldToCell(wsMax, maxX, maxY);
		maxX -= 1;
		maxY -= 1;
		hdr.width = maxX - minX + 1;
		hdr.height = maxY - minY + 1;
		hdr.dataCount = 0;
	}

	bool invalidWS = wsMin.x == FLT_MIN || wsMin.y == FLT_MIN || wsMax.x == FLT_MAX || wsMax.y == FLT_MAX || wsMin.x == FLT_MAX || wsMin.y == FLT_MAX || wsMax.x == FLT_MIN || wsMax.y == FLT_MIN;
	invalidWS = invalidWS || hdr.width <= 0 || hdr.height <= 0 || hdr.width > kMaxWorldspaceCells || hdr.height > kMaxWorldspaceCells;

	if (invalidWS) {
		logger::warn("[Unified Water] [Cache] {}: Invalid WorldSpace - skipping", editorID.c_str());
		diskCache = {};
		return;
	}

	logger::info("[Unified Water] [Cache] {}: Building disk cache...", editorID.c_str());

	const auto files = worldSpace->sourceFiles.array;
	PluginCopies copies;
	const SKSE::stl::scope_exit keepCopies([&]() noexcept {
		std::scoped_lock lock(pluginCopiesMutex);
		pluginCopies.insert(copies.begin(), copies.end());
	});

	auto cellData = std::vector<CellData>(hdr.width * hdr.height);

	int32_t waterCellCount = 0;
	int32_t precacheFallbackCount = 0;
	int32_t skippedMissingCellDataCount = 0;
	int32_t skippedInvalidHeightCount = 0;
	int32_t skippedUnresolvedFormCount = 0;
	int32_t firstUnresolvedFormX = 0;
	int32_t firstUnresolvedFormY = 0;
	RE::FormID firstUnresolvedFormID = 0;

	for (auto y = minY; y <= maxY; ++y) {
		for (auto x = minX; x <= maxX; ++x) {
			const int32_t idx = (y - minY) * hdr.width + x - minX;

			RE::FormID formID = 0;
			float landHeight = FLT_MAX;
			float waterHeight = FLT_MAX;

			if (!TryGetCellData(worldSpace, files, x, y, formID, waterHeight, landHeight, copies)) {
				if (!hasPrecache) {
					skippedMissingCellDataCount++;
					cellData[idx] = {};
					continue;
				}

				const auto precacheIdx = static_cast<size_t>(idx);
				if (precacheIdx >= preCache.heights.size()) {
					// Corrupt precache files can have headers that outlive their payload
					skippedMissingCellDataCount++;
					cellData[idx] = {};
					continue;
				}

				const auto [land, water] = preCache.heights[precacheIdx];
				landHeight = land;
				waterHeight = water;
				precacheFallbackCount++;
			}

			const bool validHeights = IsValidCellHeight(waterHeight) && IsValidCellHeight(landHeight);

			if (validHeights && waterHeight > landHeight) {
				if (!formID && worldSpace->worldWater)
					formID = worldSpace->worldWater->formID;  // Use default world water if no water form set
			} else {
				if (!validHeights)
					skippedInvalidHeightCount++;
				// Discard invalid tiles before they can generate floating water planes
				formID = 0;
			}

			const RE::FormID requestedFormID = formID;
			RE::TESWaterForm* form = LookupWaterForm(formID);

			if (!form && requestedFormID && worldSpace->worldWater && requestedFormID != worldSpace->worldWater->formID) {
				formID = worldSpace->worldWater->formID;
				form = LookupWaterForm(formID);
			}

			if (requestedFormID && !form) {
				if (!skippedUnresolvedFormCount) {
					firstUnresolvedFormX = x;
					firstUnresolvedFormY = y;
					firstUnresolvedFormID = requestedFormID;
				}
				skippedUnresolvedFormCount++;
				cellData[idx] = {};
				continue;
			}

			if (form)
				waterCellCount++;

			cellData[idx] = { landHeight, waterHeight, formID, form };
		}
	}

	if (skippedUnresolvedFormCount) {
		logger::warn("[Unified Water] [Cache] {}: Skipped {} cells due to unresolvable water forms (first at {},{} form {:08X})",
			editorID.c_str(), skippedUnresolvedFormCount, firstUnresolvedFormX, firstUnresolvedFormY, firstUnresolvedFormID);
	}

	if (precacheFallbackCount || skippedMissingCellDataCount || skippedInvalidHeightCount) {
		logger::debug("[Unified Water] [Cache] {}: {} cells used precache fallback, {} cells skipped due to missing data, {} cells skipped due to invalid heights",
			editorID.c_str(), precacheFallbackCount, skippedMissingCellDataCount, skippedInvalidHeightCount);
	}

	logger::debug("[Unified Water] [Cache] {}: Generating instructions for {} water cells...", editorID.c_str(), waterCellCount);

	int32_t instructionCount;
	GenerateInstructions(4, diskCache, cellData, instructionCount);
	logger::debug("[Unified Water] [Cache] {}: LOD4 - {} instructions generated", editorID.c_str(), instructionCount);

	GenerateInstructions(8, diskCache, cellData, instructionCount);
	logger::debug("[Unified Water] [Cache] {}: LOD8 - {} instructions generated", editorID.c_str(), instructionCount);

	GenerateInstructions(16, diskCache, cellData, instructionCount);
	logger::debug("[Unified Water] [Cache] {}: LOD16 - {} instructions generated", editorID.c_str(), instructionCount);

	GenerateInstructions(32, diskCache, cellData, instructionCount);
	logger::debug("[Unified Water] [Cache] {}: LOD32 - {} instructions generated", editorID.c_str(), instructionCount);

	diskCache.header.dataCount = static_cast<int32_t>(diskCache.instructions.size());

	const auto t1 = std::chrono::steady_clock::now();
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
	logger::info("[Unified Water] [Cache] {}: Cache generated in {} ms", worldSpace->GetFormEditorID(), ms);
}

void WaterCache::GenerateInstructions(const int32_t lodLevel, DiskCache& diskCache, const std::vector<CellData>& cellData, int32_t& instructionCount)
{
	instructionCount = 0;
	const auto& hdr = diskCache.header;
	const auto& [minX, minY, maxX, maxY] = hdr.bounds;
	int32_t lodMinX, lodMinY, lodMaxX, lodMaxY;
	GetLODCoords(lodLevel, minX, minY, lodMinX, lodMinY);
	GetLODCoords(lodLevel, maxX, maxY, lodMaxX, lodMaxY);

	auto& instructions = diskCache.instructions;
	instructions.reserve(lodLevel == 4 ? cellData.size() : cellData.size() / 5);
	std::vector<bool> processed(lodLevel * lodLevel);

	// Loop over all lod chunks
	for (int32_t lodY = lodMinY; lodY <= lodMaxY; ++lodY) {
		for (int32_t lodX = lodMinX; lodX <= lodMaxX; ++lodX) {
			// Chunk base coordinates
			const int32_t baseX = lodX * lodLevel - minX;
			const int32_t baseY = lodY * lodLevel - minY;

			int32_t cellsRemaining = lodLevel * lodLevel;
			std::ranges::fill(processed, false);

			// Loop over all cells within the chunk
			for (int32_t localY = 0; localY < lodLevel; ++localY) {
				for (int32_t localX = 0; localX < lodLevel; ++localX) {
					const size_t localIndex = localY * lodLevel + localX;
					// Skip any processed cells
					if (processed[localIndex])
						continue;

					// Array relative cell coordinates
					const int32_t cellX = baseX + localX;
					const int32_t cellY = baseY + localY;

					// Skip any cells outside the map
					if (cellX < 0 || cellX >= hdr.width || cellY < 0 || cellY >= hdr.height) {
						processed[localIndex] = true;
						cellsRemaining--;
						continue;
					}

					const int32_t cellIndex = cellY * hdr.width + cellX;
					const auto& [heights, formID, form] = cellData[cellIndex];

					// Skip any cells without water
					if (!form) {
						processed[localIndex] = true;
						cellsRemaining--;
						continue;
					}

					// Neighbouring cells must match target values to merge
					const float targetHeight = heights.water;
					const auto targetType = formID;
					const uint8_t targetFlags = form->flags.underlying();

					int32_t size = 1;
					int32_t maxSize = 1;
					if (lodLevel > 4) {
						// For LOD 4 we don't want combined meshes, they need to be toggled off as real cells load
						// For others, size can only grow to what's left in the chunk or the maximum map dimensions
						maxSize = std::min(lodLevel - localX, lodLevel - localY);
						maxSize = std::min(maxSize, hdr.width - cellX);
						maxSize = std::min(maxSize, hdr.height - cellY);
					}

					// Try to grow to the largest square possible starting at localX/localY
					for (int32_t candidateSize = 2; candidateSize <= maxSize; ++candidateSize) {
						bool failed = false;

						// Check new top row
						const int32_t newRowY = localY + candidateSize - 1;
						for (int32_t dx = 0; dx < candidateSize; ++dx) {
							const int32_t rx = baseX + (localX + dx);
							const int32_t ry = baseY + newRowY;
							const int32_t idx = ry * hdr.width + rx;
							const int32_t cLocalIdx = newRowY * lodLevel + localX + dx;
							const auto& [cHeights, cFormID, cForm] = cellData[idx];
							if (processed[cLocalIdx] || !cForm || cHeights.water != targetHeight || cFormID != targetType || cForm->flags.underlying() != targetFlags) {
								failed = true;
								break;
							}
						}

						if (failed)
							break;

						// Check new right column, excluding the corner already checked above
						const int32_t newColX = localX + candidateSize - 1;
						for (int32_t dy = 0; dy < candidateSize - 1; ++dy) {
							const int32_t rx = baseX + newColX;
							const int32_t ry = baseY + (localY + dy);
							const int32_t idx = ry * hdr.width + rx;
							const int32_t cLocalIdx = (localY + dy) * lodLevel + newColX;
							const auto& [cHeights, cFormID, cForm] = cellData[idx];
							if (processed[cLocalIdx] || !cForm || cHeights.water != targetHeight || cFormID != targetType || cForm->flags.underlying() != targetFlags) {
								failed = true;
								break;
							}
						}

						if (failed)
							break;

						// Success for this candidate size
						size = candidateSize;
					}

					// Mark all cells within this group as processed
					for (int32_t yy = localY; yy < localY + size; ++yy) {
						for (int32_t xx = localX; xx < localX + size; ++xx) {
							processed[yy * lodLevel + xx] = true;
						}
					}
					cellsRemaining -= size * size;
					instructionCount++;

					Instruction instruction;
					instruction.lodLevel = lodLevel;
					instruction.form.id = formID;
					// Convert back to game cell coords
					instruction.x = cellX + minX;
					instruction.y = cellY + minY;
					instruction.size = size;
					instruction.waterHeight = targetHeight;

					// Add new instruction to list
					instructions.push_back(instruction);

					if (cellsRemaining <= 0)
						break;
				}

				if (cellsRemaining <= 0)
					break;
			}
		}
	}
}

WaterCache::Chunks WaterCache::ChunksOf(const std::vector<Instruction>& instructions)
{
	Chunks chunks;
	int32_t skippedInvalidInstructionCount = 0;
	int32_t skippedUnresolvedFormCount = 0;

	for (auto instruction : instructions) {
		// The file could be damaged.
		if (!std::has_single_bit(instruction.lodLevel) || !IsValidCellHeight(instruction.waterHeight)) {
			skippedInvalidInstructionCount++;
			continue;
		}

		const auto formID = instruction.form.id;
		instruction.form.ptr = LookupWaterForm(formID);
		if (!instruction.form.ptr) {
			if (!skippedUnresolvedFormCount) {
				logger::warn("[Unified Water] [Cache] Failed to load WaterForm {:08X} at LOD{} cell {},{} - skipping instruction",
					formID, instruction.lodLevel, instruction.x, instruction.y);
			}
			skippedUnresolvedFormCount++;
			continue;
		}

		if (!instruction.form.ptr->IsInitialized()) {
			logger::warn("[Unified Water] [Cache] WaterForm {:08X} is not initialized", formID);
			instruction.form.ptr->InitItemImpl();
		}

		chunks[ChunkKey(instruction.lodLevel, instruction.x, instruction.y)].push_back(instruction);
	}

	if (skippedInvalidInstructionCount) {
		logger::warn("[Unified Water] [Cache] Skipped {} invalid cached instructions", skippedInvalidInstructionCount);
	}

	if (skippedUnresolvedFormCount > 1) {
		logger::warn("[Unified Water] [Cache] Skipped {} cached instructions with unresolvable water forms", skippedUnresolvedFormCount);
	}

	return chunks;
}

std::vector<RE::TESWorldSpace*> WaterCache::GetValidWorldSpaces()
{
	auto validWorldSpaces = std::vector<RE::TESWorldSpace*>();

	for (auto* child : CS_ENGINE_READ(Data, RE::TESDataHandler::GetSingleton())->GetFormArray<RE::TESWorldSpace>()) {
		auto* worldSpace = WaterParent(child);
		if (!worldSpace->worldWater || std::ranges::find(validWorldSpaces, worldSpace) != validWorldSpaces.end())
			continue;

		// The EditorID names the file.
		if (const auto* editorID = worldSpace->GetFormEditorID(); !editorID || !*editorID) {
			logger::warn("[Unified Water] [Cache] WorldSpace {:08X} has no EditorID - skipping", worldSpace->GetFormID());
			continue;
		}

		validWorldSpaces.push_back(worldSpace);
	}

	return validWorldSpaces;
}

std::string WaterCache::FileName(const RE::TESWorldSpace* worldSpace)
{
	return std::format("{}_cache.wc", worldSpace->GetFormEditorID());
}

void WaterCache::GetLODCoords(const int32_t lodLevel, const int32_t x, const int32_t y, int32_t& outX, int32_t& outY)
{
	outX = x >= 0 ? x / lodLevel : (x - (lodLevel - 1)) / lodLevel;
	outY = y >= 0 ? y / lodLevel : (y - (lodLevel - 1)) / lodLevel;
}

void WaterCache::ShrinkPluginCopies()
{
	PluginCopies copies;
	{
		std::scoped_lock lock(pluginCopiesMutex);
		copies.swap(pluginCopies);
	}
	if (copies.empty())
		return;
	GameThread::Write("Unified Water: the buffers of its plugin file copies", [copies = std::move(copies)] {
		constexpr std::uint32_t kBufferBytes = 0x10000;  // the engine's own, for a file opened without a size
		std::uint64_t freed = 0;
		for (auto* copy : copies) {
			// The engine holds this file in memory as a whole.
			if (!copy->file || copy->bufferAllocSize <= kBufferBytes)
				continue;
			freed += copy->bufferAllocSize - kBufferBytes;
			copy->CloseTES(true);
			copy->bufferAllocSize = kBufferBytes;
			// Engine code on the copy's thread expects it open.
			if (!copy->OpenTES(RE::NiFile::OpenMode::kReadOnly, false))
				logger::error("[Unified Water] [Cache] Could not open {} again", copy->fileName);
		}
		logger::info("[Unified Water] [Cache] Freed {} MiB of buffers of {} plugin file copies", freed >> 20, copies.size());
	});
}

bool WaterCache::TryGetCellData(RE::TESWorldSpace* worldSpace, RE::TESFileArray* files, const int32_t x, const int32_t y, RE::FormID& outFormID, float& outWaterHeight, float& outLandHeight, PluginCopies& copies)
{
	const auto open = [&](RE::TESFile* a_file) {
		auto* copy = a_file->Duplicate();
		if (copy && copy != a_file)
			copies.insert(copy);
		return copy;
	};
	outFormID = 0;
	outWaterHeight = FLT_MAX;
	outLandHeight = FLT_MAX;

	const auto size = static_cast<int32_t>(files->size());
	const auto arrayData = files->data();

	int32_t fileIndex = size - 1;
	RE::TESFile* file = open(arrayData[fileIndex]);
	bool foundWaterData = false;
	bool foundLandData = false;

	// Search through the files in reverse load order to find the cell and read the water height and waterForm FormID
	do {
		if (file && file->SeekCell(worldSpace, x, y)) {
			ReadWaterData(file, outWaterHeight, outFormID);
			foundWaterData = true;
			break;
		}
		file = --fileIndex >= 0 ? open(arrayData[fileIndex]) : nullptr;
	} while (fileIndex >= 0);

	if (outFormID)
		outFormID = file->GetRuntimeFormID(outFormID);

	// Continue searching from the previous file to find the original record for the cell, this always has the landscape data - extract land height
	do {
		if (file && file->SeekCell(worldSpace, x, y) && file->SeekLandscapeForCurrentCell()) {
			ReadMinLandHeightData(file, outLandHeight);
			foundLandData = true;
			break;
		}
		file = --fileIndex >= 0 ? open(arrayData[fileIndex]) : nullptr;
	} while (fileIndex >= 0);

	if (!foundWaterData || !foundLandData) {
		outFormID = 0;
		outWaterHeight = FLT_MIN;
		outLandHeight = 0;
		return false;
	}

	if (outWaterHeight == FLT_MAX)
		outWaterHeight = worldSpace->defaultWaterHeight;
	if (outLandHeight == FLT_MAX)
		outLandHeight = worldSpace->defaultLandHeight;

	return foundWaterData && foundLandData;
}

void WaterCache::ReadWaterData(RE::TESFile* file, float& waterHeight, RE::FormID& formID)
{
	if (!file->SeekNextSubrecordType(Util::FCC("XCLW")))
		return;

	file->ReadData(&waterHeight, 4);
	if (file->isBigEndian)
		waterHeight = std::bit_cast<float>(_byteswap_ulong(std::bit_cast<uint32_t>(waterHeight)));

	if (!file->SeekNextSubrecordType(Util::FCC("XCWT")))
		return;

	file->ReadData(&formID, 4);
	if (file->isBigEndian)
		formID = _byteswap_ulong(formID);
}

void WaterCache::ReadMinLandHeightData(RE::TESFile* file, float& minHeight)
{
	if (!file->SeekNextSubrecordType(Util::FCC("VHGT")))
		return;

	struct VHGTData
	{
		float offset;
		int8_t deltas[1089];
		byte padding[3];
	};
	VHGTData data;

	file->ReadData(&data, 1096);

	float offset = data.offset;
	if (file->isBigEndian)
		offset = std::bit_cast<float>(_byteswap_ulong(std::bit_cast<std::uint32_t>(offset)));

	for (size_t y = 0; y < 33; y++) {
		float rowOffset = 0;
		offset += static_cast<float>(data.deltas[y * 33]);

		for (size_t x = 0; x < 33; x++) {
			const size_t index = y * 33 + x;

			if (x != 0)
				rowOffset += static_cast<float>(data.deltas[index]);

			const float height = (rowOffset + offset) * 8.0f;
			minHeight = std::min(height, minHeight);
		}
	}
}

void WaterCache::TryWriteCacheToFile(const std::string& name, const CacheHeader& header, const std::vector<Instruction>& vec)
{
	namespace fs = std::filesystem;
	const fs::path path = Util::PathHelpers::GetUnifiedWaterCachePath() / name;

	std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
	if (!ofs) {
		logger::error("[Unified Water] [Cache] Failed to open '{}' for writing", path.string());
		return;
	}

	ofs.write(reinterpret_cast<const char*>(&header), sizeof(header));
	ofs.write(reinterpret_cast<const char*>(vec.data()), vec.size() * sizeof(Instruction));

	if (!ofs.good())
		logger::error("[Unified Water] [Cache] Failed to write cache '{}'", path.string());
}

template <class Header, class T>
bool WaterCache::TryReadCacheFromFile(const std::string& name, Header& header, std::vector<T>& vec)
{
	namespace fs = std::filesystem;
	const fs::path path = Util::PathHelpers::GetUnifiedWaterCachePath() / name;
	if (!fs::exists(path))
		return false;

	std::ifstream ifs(path, std::ios::binary);
	if (!ifs) {
		logger::error("[Unified Water] [Cache] Failed to open '{}' for reading", path.string());
		return false;
	}

	ifs.read(reinterpret_cast<char*>(&header), sizeof(header));
	if (!ifs || header.label != Header{}.label) {
		logger::info("[Unified Water] [Cache] '{}' is damaged or of another layout", path.string());
		return false;
	}

	// Under a mod manager's virtual folder, a query by path may miss a file that was just written.
	ifs.seekg(0, std::ios::end);
	const auto end = static_cast<std::streamoff>(ifs.tellg());
	ifs.seekg(sizeof(header));
	const auto fileSize = static_cast<std::uintmax_t>(std::max<std::streamoff>(end, 0));
	if (!ifs || fileSize < sizeof(header) || header.dataCount < 0 || static_cast<std::uintmax_t>(header.dataCount) > (fileSize - sizeof(header)) / sizeof(T)) {
		logger::error("[Unified Water] [Cache] Payload size mismatch for '{}'", path.string());
		return false;
	}

	vec.resize(header.dataCount);
	if (!vec.empty()) {
		ifs.read(reinterpret_cast<char*>(vec.data()), vec.size() * sizeof(T));
		if (!ifs.good()) {
			logger::error("[Unified Water] [Cache] Failed to read payload for '{}'", path.string());
			return false;
		}
	}
	return true;
}
