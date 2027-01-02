#include "WaterCache.h"
#include "Snapshot/EngineReads.h"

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
}

std::vector<WaterCache::Instruction> WaterCache::GetInstructions(RE::TESWorldSpace* worldSpace, const uint32_t lodLevel, const int32_t x, const int32_t y) const
{
	std::vector<Instruction> instructions;
	const auto loaded = worlds.load(std::memory_order_acquire);
	const auto world = loaded->find(WaterParent(worldSpace)->GetFormID());
	if (world == loaded->end())
		return instructions;

	const auto& [bounds, cells] = world->second;
	const auto level = static_cast<int32_t>(lodLevel);
	const auto cellAt = [&](const int32_t localX, const int32_t localY) -> const Cell* {
		const int32_t cellX = x + localX - bounds.minX;
		const int32_t cellY = y + localY - bounds.minY;
		if (cellX < 0 || cellX >= bounds.width || cellY < 0 || cellY >= bounds.height)
			return nullptr;
		const auto& cell = cells[static_cast<size_t>(cellY) * bounds.width + cellX];
		return cell.form ? &cell : nullptr;
	};

	std::vector<bool> covered(static_cast<size_t>(lodLevel) * lodLevel);
	for (int32_t localY = 0; localY < level; ++localY) {
		for (int32_t localX = 0; localX < level; ++localX) {
			const auto* first = cellAt(localX, localY);
			if (!first || covered[localY * level + localX])
				continue;

			const auto fits = [&](const int32_t a_x, const int32_t a_y) {
				const auto* cell = cellAt(a_x, a_y);
				return cell && !covered[a_y * level + a_x] && cell->form == first->form && cell->waterHeight == first->waterHeight;
			};
			// Level 4's tiles stay one cell each, as each is hidden when its cell loads. The others take the largest square of equal water.
			const int32_t maxSize = level > 4 ? std::min(level - localX, level - localY) : 1;
			int32_t size = 1;
			for (; size < maxSize; ++size) {
				bool grows = true;
				for (int32_t i = 0; grows && i <= size; ++i)
					grows = fits(localX + i, localY + size) && fits(localX + size, localY + i);
				if (!grows)
					break;
			}
			for (int32_t coveredY = localY; coveredY < localY + size; ++coveredY)
				for (int32_t coveredX = localX; coveredX < localX + size; ++coveredX)
					covered[coveredY * level + coveredX] = true;

			instructions.push_back({ .form = first->form, .x = x + localX, .y = y + localY, .size = static_cast<uint32_t>(size), .waterHeight = first->waterHeight });
		}
	}
	return instructions;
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
			std::vector<DiskCell> cells;
			if (TryReadCacheFromFile(FileName(worldSpace), header, cells) && header.identity == identity && header.bounds.Holds(cells.size()))
				loaded->emplace(worldSpace->GetFormID(), World{ header.bounds, Resolve(cells) });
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
			Bounds bounds;
			const auto cells = ReadCells(worldSpace, bounds);
			TryWriteCacheToFile(FileName(worldSpace), CacheHeader{ .dataCount = static_cast<int32_t>(cells.size()), .identity = identity, .bounds = bounds }, cells);
			++progress.done;
			jobs.count_down();
		});
		if (!posted)
			jobs.count_down();
	}
	jobs.wait();
	progress.total = 0;
}

std::vector<WaterCache::DiskCell> WaterCache::ReadCells(RE::TESWorldSpace* worldSpace, Bounds& bounds)
{
	const auto t0 = std::chrono::steady_clock::now();

	const auto editorID = worldSpace->editorID;

	bool hasPrecache = false;
	PreCache preCache;

	const auto wsMin = worldSpace->minimumCoords;
	const auto wsMax = worldSpace->maximumCoords;

	if (editorID == "Tamriel") {
		hasPrecache = TryReadCacheFromFile("Tamriel_precache.wpc", preCache.header, preCache.heights);
		if (!hasPrecache)
			logger::warn("[Unified Water] [Cache] Tamriel: Failed to load precache, falling back to generation");
	}
	if (hasPrecache) {
		const auto& header = preCache.header;
		bounds = { header.bounds.minX, header.bounds.minY, header.width, header.height };
	} else {
		int32_t maxX, maxY;
		Util::WorldToCell(wsMin, bounds.minX, bounds.minY);
		Util::WorldToCell(wsMax, maxX, maxY);
		bounds.width = maxX - bounds.minX;
		bounds.height = maxY - bounds.minY;
	}

	bool invalidWS = wsMin.x == FLT_MIN || wsMin.y == FLT_MIN || wsMax.x == FLT_MAX || wsMax.y == FLT_MAX || wsMin.x == FLT_MAX || wsMin.y == FLT_MAX || wsMax.x == FLT_MIN || wsMax.y == FLT_MIN;
	invalidWS = invalidWS || !bounds.Valid();

	if (invalidWS) {
		logger::warn("[Unified Water] [Cache] {}: Invalid WorldSpace - skipping", editorID.c_str());
		bounds = {};
		return {};
	}

	logger::info("[Unified Water] [Cache] {}: Building disk cache...", editorID.c_str());

	const auto files = worldSpace->sourceFiles.array;
	PluginCopies copies;
	const SKSE::stl::scope_exit keepCopies([&]() noexcept {
		std::scoped_lock lock(pluginCopiesMutex);
		pluginCopies.insert(copies.begin(), copies.end());
	});

	std::vector<DiskCell> cells(static_cast<size_t>(bounds.width) * bounds.height);

	int32_t waterCellCount = 0;
	int32_t precacheFallbackCount = 0;
	int32_t skippedMissingCellDataCount = 0;
	int32_t skippedInvalidHeightCount = 0;
	int32_t skippedUnresolvedFormCount = 0;
	int32_t firstUnresolvedFormX = 0;
	int32_t firstUnresolvedFormY = 0;
	RE::FormID firstUnresolvedFormID = 0;

	for (auto y = bounds.minY; y < bounds.minY + bounds.height; ++y) {
		for (auto x = bounds.minX; x < bounds.minX + bounds.width; ++x) {
			const auto idx = static_cast<size_t>(y - bounds.minY) * bounds.width + x - bounds.minX;

			RE::FormID formID = 0;
			float landHeight = FLT_MAX;
			float waterHeight = FLT_MAX;

			const auto records = ReadCellRecords(worldSpace, files, x, y, formID, waterHeight, landHeight, copies);
			if (records != CellRecords::kCellAndLand && hasPrecache) {
				// A damaged precache can have a header that promises more than it holds.
				if (idx >= preCache.heights.size()) {
					skippedMissingCellDataCount++;
					continue;
				}
				formID = 0;
				landHeight = preCache.heights[idx].land;
				waterHeight = preCache.heights[idx].water;
				precacheFallbackCount++;
			} else if (records == CellRecords::kNone) {
				skippedMissingCellDataCount++;
				continue;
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
				continue;
			}

			if (form) {
				waterCellCount++;
				cells[idx] = { formID, waterHeight };
			}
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

	const auto t1 = std::chrono::steady_clock::now();
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
	logger::info("[Unified Water] [Cache] {}: Cache generated in {} ms, {} cells with water", worldSpace->GetFormEditorID(), ms, waterCellCount);
	return cells;
}

std::vector<WaterCache::Cell> WaterCache::Resolve(const std::vector<DiskCell>& diskCells)
{
	std::vector<Cell> cells(diskCells.size());
	int32_t skippedInvalidHeightCount = 0;
	int32_t skippedUnresolvedFormCount = 0;
	// Neighbours mostly share their form.
	RE::FormID lastID = 0;
	RE::TESWaterForm* last = nullptr;

	for (size_t i = 0; i < cells.size(); ++i) {
		const auto& [formID, waterHeight] = diskCells[i];
		if (!formID)
			continue;
		// The file could be damaged.
		if (!IsValidCellHeight(waterHeight)) {
			skippedInvalidHeightCount++;
			continue;
		}
		if (formID != lastID) {
			lastID = formID;
			last = LookupWaterForm(formID);
			if (last && !last->IsInitialized()) {
				logger::warn("[Unified Water] [Cache] WaterForm {:08X} is not initialized", formID);
				last->InitItemImpl();
			}
		}
		if (!last) {
			if (!skippedUnresolvedFormCount)
				logger::warn("[Unified Water] [Cache] Failed to load WaterForm {:08X} - skipping its cells", formID);
			skippedUnresolvedFormCount++;
			continue;
		}
		cells[i] = { last, waterHeight };
	}

	if (skippedInvalidHeightCount)
		logger::warn("[Unified Water] [Cache] Skipped {} cached cells with invalid water heights", skippedInvalidHeightCount);
	if (skippedUnresolvedFormCount > 1)
		logger::warn("[Unified Water] [Cache] Skipped {} cached cells with unresolvable water forms", skippedUnresolvedFormCount);
	return cells;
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

WaterCache::CellRecords WaterCache::ReadCellRecords(RE::TESWorldSpace* worldSpace, RE::TESFileArray* files, const int32_t x, const int32_t y, RE::FormID& outFormID, float& outWaterHeight, float& outLandHeight, PluginCopies& copies)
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

	if (!foundWaterData)
		return CellRecords::kNone;

	if (outWaterHeight == FLT_MAX)
		outWaterHeight = worldSpace->defaultWaterHeight;
	if (outLandHeight == FLT_MAX)
		outLandHeight = worldSpace->defaultLandHeight;

	return foundLandData ? CellRecords::kCellAndLand : CellRecords::kCell;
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

void WaterCache::TryWriteCacheToFile(const std::string& name, const CacheHeader& header, const std::vector<DiskCell>& vec)
{
	namespace fs = std::filesystem;
	const fs::path path = Util::PathHelpers::GetUnifiedWaterCachePath() / name;

	std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
	if (!ofs) {
		logger::error("[Unified Water] [Cache] Failed to open '{}' for writing", path.string());
		return;
	}

	ofs.write(reinterpret_cast<const char*>(&header), sizeof(header));
	ofs.write(reinterpret_cast<const char*>(vec.data()), vec.size() * sizeof(DiskCell));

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
