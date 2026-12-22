#include "Flowmap.h"
#include "FlowmapCacheSelection.h"
#include "FlowmapLayout.h"

#include "LoadWatchdog.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "WaterCache.h"
#include <DDSTextureLoader.h>
#include <DirectXTex.h>

namespace
{
	// Generated atlases never extend past the cache's worldspace bound, so neither may a parsed offset.
	constexpr auto kMaxCellRadius = WaterCache::kMaxWorldspaceCells / 2;
}

bool Flowmap::IsValid() const
{
	return width > 0 && height > 0 && flowmapTex && flowmapTex->rendererTexture &&
	       flowmapTex->rendererTexture->texture && flowmapTex->rendererTexture->resourceView;
}

bool Flowmap::TryGetFlowmap(RE::NiPointer<RE::NiSourceTexture>& outFlowmapTex) const
{
	if (!IsValid())
		return false;

	outFlowmapTex = this->flowmapTex;
	return true;
}

bool Flowmap::LoadOrGenerateFlowmap()
{
	if (!LoadFlowmap()) {
		logger::info("[Unified Water] [Flowmap] Could not load flowmap - regenerating...");
		return RegenerateAndLoadFlowmap();
	}

	return true;
}

bool Flowmap::RegenerateAndLoadFlowmap()
{
	std::filesystem::path generatedPath;
	if (!GenerateFlowmap(generatedPath)) {
		logger::error("[Unified Water] [Flowmap] Failed to generate flowmap");
		return false;
	}

	if (!LoadFlowmap(generatedPath)) {
		logger::error("[Unified Water] [Flowmap] Failed to load generated flowmap '{}'; retaining the previous map", generatedPath.string());
		return false;
	}

	if (!PersistSelection(generatedPath)) {
		logger::warn("[Unified Water] [Flowmap] Replacement loaded but selection could not be saved; retaining old caches");
		return true;
	}

	LoadWatchdog::SetStep("clearing old flowmaps", "file access to Data\\textures\\water\\flowmaps is blocked (mod manager virtual file system or antivirus)");
	std::vector<std::filesystem::path> cachedPaths;
	FindUnpackedFlowmaps(cachedPaths);
	if (FindFlowmaps(cachedPaths)) {
		const auto generatedName = Util::ToLower(generatedPath.filename().string());
		for (const auto& path : cachedPaths) {
			if (Util::ToLower(path.filename().string()) == generatedName)
				continue;
			std::error_code ec;
			std::filesystem::remove(path, ec);
			if (ec)
				logger::warn("[Unified Water] [Flowmap] Cannot remove obsolete cache '{}': {}", path.string(), ec.message());
		}
	}
	logger::debug("[Unified Water] [Flowmap] Flowmap regenerated and loaded");
	return true;
}

namespace
{
	/**
	 * @brief Whether a DDS file has a readable header and all the pixel data that header promises.
	 * The engine's loader must only get such a file: when a load fails, CreateTextureFromDDS (SE 75509, AE 77301) still sets the
	 * reference count of the texture it did not get, and the game crashes.
	 * @param path The DDS file.
	 * @return True if the file holds a complete 2D texture.
	 */
	bool IsCompleteDDS(const std::filesystem::path& path)
	{
		DirectX::TexMetadata meta{};
		DirectX::DDSMetaData header{};
		if (const auto hr = DirectX::GetMetadataFromDDSFileEx(path.c_str(), DirectX::DDS_FLAGS_NONE, meta, &header); FAILED(hr)) {
			logger::warn("[Unified Water] [Flowmap] Can't read the header of {}: hr={:08X}", path.string(), static_cast<uint32_t>(hr));
			return false;
		}
		if (meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.arraySize != 1 || !meta.width || !meta.height || !meta.mipLevels) {
			logger::warn("[Unified Water] [Flowmap] {} is not a single 2D texture", path.string());
			return false;
		}

		// "DDS " and its header, then the extended header of a DX10 file.
		uintmax_t expected = 4 + 124 + (header.IsDX10() ? 20 : 0);
		for (size_t mip = 0; mip < meta.mipLevels; ++mip) {
			size_t rowPitch = 0, slicePitch = 0;
			if (FAILED(DirectX::ComputePitch(meta.format, std::max<size_t>(1, meta.width >> mip), std::max<size_t>(1, meta.height >> mip), rowPitch, slicePitch))) {
				logger::warn("[Unified Water] [Flowmap] {} has an unsupported format", path.string());
				return false;
			}
			expected += slicePitch;
		}

		std::error_code ec;
		const auto size = std::filesystem::file_size(path, ec);
		if (ec) {
			logger::warn("[Unified Water] [Flowmap] Can't read the size of {}: {}", path.string(), ec.message());
			return false;
		}
		if (size < expected) {
			logger::warn("[Unified Water] [Flowmap] {} is incomplete: {} of {} bytes", path.string(), size, expected);
			return false;
		}
		return true;
	}
}

bool Flowmap::FindFlowmaps(std::vector<std::filesystem::path>& paths)
{
	namespace fs = std::filesystem;
	const fs::path dir = Util::PathHelpers::GetDataPath() / "textures" / "water" / "flowmaps";
	std::error_code ec;
	fs::directory_iterator entry(dir, ec);
	const fs::directory_iterator end;
	for (; !ec && entry != end; entry.increment(ec)) {
		// Only generated atlases are candidates, so a stray or hand-renamed file never blocks reuse or gets deleted.
		if (!WaterFlowmapLayout::ParseFilename(Util::PathHelpers::ToUtf8(entry->path().filename()), kMaxCellRadius))
			continue;
		if (entry->is_regular_file(ec))
			paths.push_back(entry->path());
		if (ec)
			break;
	}
	if (ec) {
		logger::warn("[Unified Water] [Flowmap] Cannot enumerate '{}': {}", dir.string(), ec.message());
		return false;
	}
	return true;
}

void Flowmap::FindUnpackedFlowmaps(std::vector<std::filesystem::path>& paths)
{
	std::error_code ec;
	std::filesystem::directory_iterator entry(Util::PathHelpers::GetDataPath() / "textures" / "water" / "flowmaps", ec);
	for (const std::filesystem::directory_iterator end; !ec && entry != end; entry.increment(ec)) {
		const auto name = Util::ToLower(entry->path().filename().string());
		if (name.starts_with("tamriel-flowmap.") && name.ends_with(".dds"))
			paths.push_back(entry->path());
	}
}

bool Flowmap::PersistSelection(const std::filesystem::path& file) const
{
	return Util::FileHelpers::WriteJsonAtomically(
		Util::PathHelpers::GetCommunityShaderPath() / "UWFlowcells.json",
		WaterFlowmapCacheSelection::Create(cacheIdentity, file.filename().string()),
		2, "Unified Water flowmap selection");
}

bool Flowmap::LoadFlowmap()
{
	const auto selectionPath = Util::PathHelpers::GetCommunityShaderPath() / "UWFlowcells.json";
	std::error_code ec;
	const bool hasSelection = std::filesystem::exists(selectionPath, ec);
	if (ec) {
		logger::warn("[Unified Water] [Flowmap] Cannot inspect cache selection: {}", ec.message());
		return false;
	}
	if (hasSelection) {
		const auto document = Util::FileHelpers::ReadJsonFile(selectionPath, "Unified Water flowmap selection", WaterFlowmapCacheSelection::MaxFileBytes);
		const auto selected = document ? WaterFlowmapCacheSelection::Read(*document, cacheIdentity) : std::nullopt;
		if (!selected) {
			logger::warn("[Unified Water] [Flowmap] Cache selection is invalid or stale; regeneration required");
			return false;
		}
		return LoadFlowmap(Util::PathHelpers::GetDataPath() / "textures" / "water" / "flowmaps" / *selected);
	}
	std::vector<std::filesystem::path> candidates;
	if (!FindFlowmaps(candidates))
		return false;
	// Timestamps cannot establish which retained cache matches the current data.
	if (candidates.size() != 1) {
		logger::warn("[Unified Water] [Flowmap] Expected one cached flowmap, found {}; regeneration required", candidates.size());
		return false;
	}
	if (!LoadFlowmap(candidates.front()))
		return false;
	PersistSelection(candidates.front());
	return true;
}

bool Flowmap::LoadFlowmap(const std::filesystem::path& file)
{
	const auto layout = WaterFlowmapLayout::ParseFilename(file.filename().string(), kMaxCellRadius);
	if (!layout) {
		logger::error("[Unified Water] [Flowmap] Invalid file name '{}'", file.string());
		return false;
	}

	// Check the header before the engine's loader sees the file: a mismatched or oversized DDS is rejected here
	// instead of being decoded and uploaded first.
	DirectX::TexMetadata meta{};
	if (FAILED(DirectX::GetMetadataFromDDSFile(file.c_str(), DirectX::DDS_FLAGS_NONE, meta)) ||
		meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.arraySize != 1 || meta.IsCubemap() ||
		!WaterFlowmapLayout::MatchesTexture(meta.width, meta.height, layout->width, layout->height) ||
		meta.format != DXGI_FORMAT_B8G8R8A8_UNORM || meta.mipLevels != 1) {
		logger::error("[Unified Water] [Flowmap] DDS header does not match a {}x{} cell flowmap: {}", layout->width, layout->height, file.string());
		return false;
	}

	LoadWatchdog::SetStep("checking the flowmap file", "file access to Data\\textures\\water\\flowmaps is blocked (mod manager virtual file system or antivirus)");
	if (!IsCompleteDDS(file))
		return false;

	auto path = std::format(R"(textures\water\flowmaps\{})", file.filename().string());
	LoadWatchdog::SetStep("loading the flowmap texture", "the game's texture loader is blocked or the flowmap file is unreadable");
	RE::NiPointer<RE::NiTexture> tex;
	RE::BSShaderManager::GetTexture(path.c_str(), true, tex, false);
	if (!tex || tex->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get()) {
		logger::error("[Unified Water] [Flowmap] Failed to load flowmap from {}", path);
		return false;
	}

	const auto sourceTex = static_cast<RE::NiSourceTexture*>(tex.get());
	if (!sourceTex->rendererTexture || !sourceTex->rendererTexture->texture || !sourceTex->rendererTexture->resourceView) {
		logger::error("[Unified Water] [Flowmap] Flowmap texture or view invalid: {}", path);
		return false;
	}

	D3D11_RESOURCE_DIMENSION resourceDimension;
	REX::W32::AsReal(sourceTex->rendererTexture->texture)->GetType(&resourceDimension);
	if (resourceDimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
		logger::error("[Unified Water] [Flowmap] Resource is not a 2D texture: {}", path);
		return false;
	}
	D3D11_TEXTURE2D_DESC desc;
	static_cast<ID3D11Texture2D*>(REX::W32::AsReal(sourceTex->rendererTexture->texture))->GetDesc(&desc);
	const bool sizeMatches = desc.Width == meta.width && desc.Height == meta.height;
	if (!sizeMatches || desc.ArraySize != 1 || desc.SampleDesc.Count != 1) {
		logger::error("[Unified Water] [Flowmap] Texture is not the file's: {} ({}x{}, cells {}x{})", path, desc.Width, desc.Height, layout->width, layout->height);
		return false;
	}

	D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc;
	REX::W32::AsReal(sourceTex->rendererTexture->resourceView)->GetDesc(&viewDesc);
	if (viewDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || viewDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
		viewDesc.Texture2D.MostDetailedMip >= desc.MipLevels) {
		logger::error("[Unified Water] [Flowmap] Texture view must expose a linear BGRA8 2D map with a loaded mip: {}", path);
		return false;
	}

	flowmapTex = RE::NiPointer(sourceTex);
	width = layout->width;
	height = layout->height;
	offsetX = layout->offsetX;
	offsetY = layout->offsetY;
	invWidth = 1.0f / static_cast<float>(width);
	invHeight = 1.0f / static_cast<float>(height);

	logger::debug("[Unified Water] [Flowmap] Flowmap loaded from {}", file.string());
	return true;
}

namespace
{
	constexpr uint32_t kTileSize = WaterFlowmapLayout::TexelsPerCell;
	constexpr size_t kBytesPerPixel = 4;

	/** @brief One decoded flow tile: its cell coordinates and its B8G8R8A8 image. */
	struct Tile
	{
		int32_t x = 0;
		int32_t y = 0;
		DirectX::ScratchImage image;
	};

	/**
	 * @brief Packs the tiles in one flowmap image (WaterFlowmapLayout::Packing) and saves it as a DDS file. The engine only reads that
	 * file, so this needs no GPU: the tiles are copied on the CPU. The shader reads single texels of the top mip, so there are no others.
	 * @param tiles The decoded tiles.
	 * @param width The flowmap's width in cells.
	 * @param height The flowmap's height in cells.
	 * @param offsetX Added to a tile's cell x to get its column.
	 * @param offsetY Added to a tile's cell y to get its row, counted from the bottom.
	 * @param path The DDS file to write.
	 * @return True if the file was written.
	 */
	bool Compose(const std::vector<Tile>& tiles, int32_t width, int32_t height, int32_t offsetX, int32_t offsetY, const std::filesystem::path& path)
	{
		// The texels of each tile, by what they hold: cells with the same flow share one, and cells without any need none.
		std::map<std::string, uint32_t> places;
		std::vector<std::optional<uint32_t>> placeOf(tiles.size());
		for (size_t i = 0; i < tiles.size(); ++i) {
			const DirectX::Image* src = tiles[i].image.GetImage(0, 0, 0);
			if (!src || src->width != kTileSize || src->height != kTileSize) {
				logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} is not {}x{}", tiles[i].x, tiles[i].y, kTileSize, kTileSize);
				continue;
			}
			std::string texels(kTileSize * kTileSize * kBytesPerPixel, '\0');
			for (size_t line = 0; line < kTileSize; ++line)
				std::memcpy(texels.data() + line * kTileSize * kBytesPerPixel, src->pixels + line * src->rowPitch, kTileSize * kBytesPerPixel);
			if (texels.find_first_not_of('\0') != std::string::npos)
				placeOf[i] = places.try_emplace(std::move(texels), static_cast<uint32_t>(places.size())).first->second;
		}

		const auto packing = WaterFlowmapLayout::Pack(std::max<uint32_t>(1, static_cast<uint32_t>(places.size())), width, height);
		if (!packing) {
			logger::error("[Unified Water] [Flowmap] Can't pack {} tiles for {}x{} cells", places.size(), width, height);
			return false;
		}
		DirectX::ScratchImage flowmap;
		if (FAILED(flowmap.Initialize2D(DXGI_FORMAT_B8G8R8A8_UNORM, packing->width, packing->height, 1, 1))) {
			logger::error("[Unified Water] [Flowmap] Failed to allocate a {}x{} image", packing->width, packing->height);
			return false;
		}
		std::memset(flowmap.GetPixels(), 0, flowmap.GetPixelsSize());
		const DirectX::Image* dst = flowmap.GetImage(0, 0, 0);
		const auto texel = [&](size_t x, size_t y) { return dst->pixels + y * dst->rowPitch + x * kBytesPerPixel; };

		std::memcpy(texel(0, 0), WaterFlowmapLayout::Signature.data(), WaterFlowmapLayout::Signature.size());
		for (const auto& [texels, place] : places) {
			const size_t x = place % packing->columns * kTileSize;
			const size_t y = packing->firstTile + place / packing->columns * kTileSize;
			for (size_t line = 0; line < kTileSize; ++line)
				std::memcpy(texel(x, y + line), texels.data() + line * kTileSize * kBytesPerPixel, kTileSize * kBytesPerPixel);
		}
		for (size_t i = 0; i < tiles.size(); ++i) {
			const auto column = static_cast<uint32_t>(tiles[i].x + offsetX);
			const auto row = static_cast<uint32_t>(tiles[i].y + offsetY);
			if (column >= static_cast<uint32_t>(width) || row >= static_cast<uint32_t>(height)) {
				logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} lies outside the flowmap", tiles[i].x, tiles[i].y);
				continue;
			}
			if (!placeOf[i])
				continue;
			// The index's rows run from the top, the cells' from the bottom.
			auto* index = texel(column, static_cast<size_t>(height) - row);
			index[2] = static_cast<uint8_t>(*placeOf[i] % packing->columns);
			index[1] = static_cast<uint8_t>(*placeOf[i] / packing->columns);
			index[3] = 255;
		}
		logger::info("[Unified Water] [Flowmap] Packed {} different tiles in {}x{}", places.size(), packing->width, packing->height);

		if (const auto hr = Util::SaveImageToFile(path, flowmap); FAILED(hr)) {
			logger::error("[Unified Water] [Flowmap] Failed to save flowmap to {}: hr={:08X}", path.string(), static_cast<uint32_t>(hr));
			return false;
		}
		return true;
	}
}

bool Flowmap::GenerateFlowmap(std::filesystem::path& generatedPath)
{
	const auto t0 = std::chrono::steady_clock::now();

	const auto tamriel = RE::TESForm::LookupByEditorID<RE::TESWorldSpace>("Tamriel");
	if (!tamriel) {
		logger::error("[Unified Water] [Flowmap] Failed to load Tamriel WorldSpace");
		return false;
	}

	int32_t worldMinX, worldMinY, worldMaxX, worldMaxY;
	Util::WorldToCell(tamriel->minimumCoords, worldMinX, worldMinY);
	Util::WorldToCell(tamriel->maximumCoords, worldMaxX, worldMaxY);
	worldMaxX -= 1;
	worldMaxY -= 1;

	// Every cell in the bounds is probed for a flow file, so absurd bounds would never finish
	if (worldMinX < -kMaxCellRadius || worldMinY < -kMaxCellRadius || worldMaxX > kMaxCellRadius || worldMaxY > kMaxCellRadius) {
		logger::warn("[Unified Water] [Flowmap] Tamriel bounds ({},{} to {},{} cells) are implausible, a plugin edits them; clamping to +-{}",
			worldMinX, worldMinY, worldMaxX, worldMaxY, kMaxCellRadius);
		worldMinX = std::max(worldMinX, -kMaxCellRadius);
		worldMinY = std::max(worldMinY, -kMaxCellRadius);
		worldMaxX = std::min(worldMaxX, kMaxCellRadius);
		worldMaxY = std::min(worldMaxY, kMaxCellRadius);
	}

	int32_t mapMinX = INT_MAX;
	int32_t mapMinY = INT_MAX;
	int32_t mapMaxX = INT_MIN;
	int32_t mapMaxY = INT_MIN;

	auto cells = std::vector<Tile>();
	cells.reserve(1024);

	LoadWatchdog::SetStep("reading flow textures", "a plugin widens Tamriel's bounds (see the clamping warning), or a Textures\\Water\\skyrim.esm flow texture can't be read");

	{
		for (auto y = worldMinY; y < worldMaxY; ++y) {
			for (auto x = worldMinX; x < worldMaxX; ++x) {
				auto path = std::format(R"(Textures\Water\skyrim.esm\flow.{}.{}.dds)", x, y);
				auto stream = RE::BSResourceNiBinaryStream(path);

				if (!stream.good())
					continue;

				const auto size = stream.stream->totalSize;
				if (size == 0 || size > WaterFlowmapLayout::MaxSourceFileBytes) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} exceeds the single-cell DDS size limit", x, y);
					continue;
				}
				std::vector<uint8_t> buffer(size);
				if (!stream.read(buffer.data(), size)) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} could not be read completely", x, y);
					continue;
				}

				DirectX::TexMetadata meta{};
				if (FAILED(DirectX::GetMetadataFromDDSMemory(buffer.data(), size, DirectX::DDS_FLAGS_NONE, meta)) ||
					meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.IsCubemap() ||
					!WaterFlowmapLayout::ValidSourceLayout(meta.width, meta.height, meta.depth, meta.arraySize, meta.mipLevels)) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} has an invalid single-cell layout", x, y);
					continue;
				}
				DirectX::ScratchImage src;
				auto hr = DirectX::LoadFromDDSMemory(buffer.data(), size, DirectX::DDS_FLAGS_NONE, nullptr, src);
				if (FAILED(hr)) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} failed to load", x, y);
					continue;
				}

				DirectX::ScratchImage conv;
				if (DirectX::IsCompressed(meta.format)) {
					hr = DirectX::Decompress(src.GetImages(), src.GetImageCount(), src.GetMetadata(), DXGI_FORMAT_B8G8R8A8_UNORM, conv);
					if (FAILED(hr)) {
						logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} failed to decompress", x, y);
						continue;
					}
				} else if (meta.format != DXGI_FORMAT_B8G8R8A8_UNORM) {
					hr = DirectX::Convert(src.GetImages(), src.GetImageCount(), src.GetMetadata(), DXGI_FORMAT_B8G8R8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.0f, conv);
					if (FAILED(hr)) {
						logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} failed to convert to the correct format", x, y);
						continue;
					}
				} else {
					conv = std::move(src);
				}

				const auto& d = conv.GetMetadata();
				if (d.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || !WaterFlowmapLayout::ValidSourceLayout(d.width, d.height, d.depth, d.arraySize, d.mipLevels) ||
					d.format != DXGI_FORMAT_B8G8R8A8_UNORM) {
					logger::warn("[Unified Water] [Flowmap] Flow texture at {},{} is invalid", x, y);
					continue;
				}

				mapMinX = std::min(mapMinX, x);
				mapMinY = std::min(mapMinY, y);
				mapMaxX = std::max(mapMaxX, x);
				mapMaxY = std::max(mapMaxY, y);

				cells.emplace_back(Tile{ x, y, std::move(conv) });
			}
		}
	}

	if (cells.empty()) {
		logger::error("[Unified Water] [Flowmap] No source flow textures found");
		return false;
	}

	const auto width = mapMaxX - mapMinX + 1;
	const auto height = mapMaxY - mapMinY + 1;
	const auto offsetX = -mapMinX;
	const auto offsetY = -mapMinY;

	logger::debug("[Unified Water] [Flowmap] Loaded {} flow textures, creating a {}x{} flow map...", cells.size(), width, height);

	static_assert(WaterFlowmapLayout::MaxCells == D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION / WaterFlowmapLayout::TexelsPerCell);
	if (!WaterFlowmapLayout::ValidCells(width, height)) {
		logger::error("[Unified Water] [Flowmap] Generated map exceeds supported dimensions");
		return false;
	}

	// A new name each time, so regenerating never overwrites the file the loaded map came from (RegenerateAndLoadFlowmap removes it later).
	const auto generation = static_cast<uint64_t>(t0.time_since_epoch().count());
	const auto filename = std::format(L"Tamriel-Flowcells.{}.{}.{}.{}.{:016X}.dds", width, height, offsetX, offsetY, generation);
	const auto path = Util::PathHelpers::GetDataPath() / "textures" / "water" / "flowmaps" / filename;

	LoadWatchdog::SetStep("saving the flowmap", "the file write is blocked (mod manager virtual file system or antivirus)");
	if (!Compose(cells, width, height, offsetX, offsetY, path))
		return false;
	generatedPath = path;

	const auto t1 = std::chrono::steady_clock::now();
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
	logger::info("[Unified Water] [Flowmap] Generated in {} ms from {} tiles, {}x{} cells", ms, cells.size(), width, height);

	return true;
}
