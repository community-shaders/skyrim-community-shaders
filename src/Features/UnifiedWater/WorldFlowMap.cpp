#include "Features/UnifiedWater/WorldFlowMap.h"

#include "Buffer.h"
#include "Features/UnifiedWater.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PublishedResources.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Game.h"

#include <DirectXTex.h>
#include <Resources/Buffers/VersionedBuffer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WaterFlowMap
{
	namespace
	{
		constexpr std::int32_t kMaxCells = WaterCache::kMaxWorldspaceCells;
		constexpr std::uint32_t kTileSize = 64;  // Water.hlsl's kFlowTileSize
		constexpr std::uint32_t kTileTexels = kTileSize * kTileSize;
		constexpr std::uint32_t kMaxMips = 7;
		constexpr std::uint32_t kMaxSourceBytes = 148 + 2 * kTileTexels * 16;

		struct Map
		{
			Grid grid;
			std::vector<std::uint32_t> words;
		};

		struct FileHeader
		{
			std::uint32_t label = Util::FCC("WFM1");
			std::uint32_t words = 0;
			std::uint64_t identity = 0;
			Grid grid;
		};
		static_assert(sizeof(FileHeader) == 32);

		std::unique_ptr<GraphResources::StructuredBuffer>& MapBuffer()
		{
			static auto& s_buffer = *new std::unique_ptr<GraphResources::StructuredBuffer>;  // lives as long as the graph's id
			return s_buffer;
		}

		std::filesystem::path FilePath() { return Util::PathHelpers::GetCommunityShaderPath() / "WaterFlowMap.bin"; }

		/** @brief So that no cell's word leads the shader out of the buffer. */
		bool Valid(const Map& a_map)
		{
			const auto& grid = a_map.grid;
			if (grid.width <= 0 || grid.height <= 0 || grid.width > kMaxCells || grid.height > kMaxCells || std::abs(grid.offsetX) > kMaxCells ||
				std::abs(grid.offsetY) > kMaxCells)
				return false;
			const auto cells = static_cast<std::size_t>(grid.width) * static_cast<std::size_t>(grid.height);
			const auto size = a_map.words.size();
			return size >= cells && std::ranges::all_of(std::span(a_map.words).first(cells), [&](std::uint32_t a_tile) {
				return !a_tile || (a_tile >= cells && a_tile + std::size_t{ kTileTexels } <= size);
			});
		}

		std::optional<Map> ReadFile(std::uint64_t a_identity)
		{
			const auto path = FilePath();
			// Under a mod manager's virtual folder, a query by path may miss a new file that opens and reads well.
			std::ifstream file(path, std::ios::binary | std::ios::ate);
			if (!file)
				return std::nullopt;
			const auto bytes = static_cast<std::uint64_t>(std::max<std::streamoff>(0, file.tellg()));
			file.seekg(0);
			FileHeader header;
			file.read(reinterpret_cast<char*>(&header), sizeof(header));
			if (!file || header.label != FileHeader{}.label || bytes != sizeof(header) + std::uint64_t{ header.words } * sizeof(std::uint32_t)) {
				logger::info("[Water] Flow map: '{}' is damaged or of another layout", path.string());
				return std::nullopt;
			}
			if (header.identity != a_identity) {
				logger::info("[Water] Flow map: '{}' is of another load order or version", path.string());
				return std::nullopt;
			}
			Map map{ .grid = header.grid, .words = std::vector<std::uint32_t>(header.words) };
			file.read(reinterpret_cast<char*>(map.words.data()), static_cast<std::streamsize>(map.words.size() * sizeof(std::uint32_t)));
			if (!file || !Valid(map)) {
				logger::warn("[Water] Flow map: '{}' can't be read or holds bad values", path.string());
				return std::nullopt;
			}
			return map;
		}

		bool WriteFile(const Map& a_map, std::uint64_t a_identity)
		{
			const FileHeader header{ .words = static_cast<std::uint32_t>(a_map.words.size()), .identity = a_identity, .grid = a_map.grid };
			std::string bytes(reinterpret_cast<const char*>(&header), sizeof(header));
			bytes.append(reinterpret_cast<const char*>(a_map.words.data()), a_map.words.size() * sizeof(std::uint32_t));
			return Util::FileHelpers::WriteFileAtomically(FilePath(), bytes, "water flow map");
		}

		/** @brief Whether a file has a name that earlier versions made: a prefix, then only numbers. Mods may ship other names. */
		bool IsOldTexture(std::string_view a_name)
		{
			constexpr std::string_view suffix = ".dds";
			for (const std::string_view prefix : { "tamriel-flowmap.", "tamriel-flowcells." })
				if (a_name.starts_with(prefix) && a_name.ends_with(suffix) && a_name.size() > prefix.size() + suffix.size())
					return a_name.substr(prefix.size(), a_name.size() - prefix.size() - suffix.size()).find_first_not_of("0123456789abcdef.-") == a_name.npos;
			return false;
		}

		/** @brief Removes the flow map textures and the selection that earlier versions wrote. Nothing reads them. */
		void RemoveOldFiles()
		{
			namespace fs = std::filesystem;
			std::vector<fs::path> files;
			std::error_code ec;
			for (const auto* name : { "UWFlowcells.json", "UWFlowmap.json", "UWLoadOrder.hash" })
				if (auto file = Util::PathHelpers::GetCommunityShaderPath() / name; fs::exists(file, ec))
					files.push_back(std::move(file));
			fs::directory_iterator entry(Util::PathHelpers::GetDataPath() / "textures" / "water" / "flowmaps", ec);
			for (const fs::directory_iterator end; !ec && entry != end; entry.increment(ec)) {
				const auto name = Util::ToLower(Util::PathHelpers::ToUtf8(entry->path().filename()));
				if (IsOldTexture(name))
					files.push_back(entry->path());
			}
			for (const auto& file : files) {
				std::error_code removed;
				if (!fs::remove(file, removed) && removed)
					logger::warn("[Water] Flow map: cannot remove the old file '{}': {}", file.string(), removed.message());
			}
		}

		using Texels = std::vector<std::uint32_t>;

		/** @brief A cell's flow texture as 64x64 B8G8R8A8 texels. Empty when the game has none or it is no such texture. */
		Texels ReadCell(std::int32_t a_x, std::int32_t a_y)
		{
			const auto refuse = [&](const char* a_why) {
				logger::warn("[Water] Flow map: the flow texture at {},{} {}", a_x, a_y, a_why);
				return Texels{};
			};
			auto stream = RE::BSResourceNiBinaryStream(std::format(R"(Textures\Water\skyrim.esm\flow.{}.{}.dds)", a_x, a_y));
			if (!stream.good())
				return {};
			const auto size = stream.stream->totalSize;
			if (size == 0 || size > kMaxSourceBytes)
				return refuse("is too large for one cell");
			std::vector<std::uint8_t> bytes(size);
			if (!stream.read(bytes.data(), size))
				return refuse("could not be read completely");

			// The size is checked before the texels are decoded.
			DirectX::TexMetadata meta{};
			if (FAILED(DirectX::GetMetadataFromDDSMemory(bytes.data(), size, DirectX::DDS_FLAGS_NONE, meta)) || meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D ||
				meta.width != kTileSize || meta.height != kTileSize || meta.depth != 1 || meta.arraySize != 1 || meta.mipLevels < 1 || meta.mipLevels > kMaxMips)
				return refuse("is not a single 64x64 texture");
			DirectX::ScratchImage source, converted;
			if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), size, DirectX::DDS_FLAGS_NONE, nullptr, source)))
				return refuse("failed to load");
			const auto* top = source.GetImage(0, 0, 0);
			constexpr auto kFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
			if (top && DirectX::IsCompressed(meta.format)) {
				if (FAILED(DirectX::Decompress(*top, kFormat, converted)))
					return refuse("failed to decompress");
				top = converted.GetImage(0, 0, 0);
			} else if (top && meta.format != kFormat) {
				if (FAILED(DirectX::Convert(*top, kFormat, DirectX::TEX_FILTER_DEFAULT, 0.0f, converted)))
					return refuse("failed to convert");
				top = converted.GetImage(0, 0, 0);
			}
			if (!top || top->format != kFormat || top->width != kTileSize || top->height != kTileSize)
				return refuse("has no texels");
			Texels texels(kTileTexels);
			for (std::size_t line = 0; line < kTileSize; ++line)
				std::memcpy(texels.data() + line * kTileSize, top->pixels + line * top->rowPitch, kTileSize * sizeof(std::uint32_t));
			return texels;
		}

		std::optional<Map> Generate()
		{
			const auto begin = std::chrono::steady_clock::now();
			const auto* tamriel = RE::TESForm::LookupByEditorID<RE::TESWorldSpace>("Tamriel");
			if (!tamriel) {
				logger::error("[Water] Flow map: the worldspace Tamriel is missing");
				return std::nullopt;
			}
			std::int32_t minX, minY, maxX, maxY;
			Util::WorldToCell(tamriel->minimumCoords, minX, minY);
			Util::WorldToCell(tamriel->maximumCoords, maxX, maxY);
			maxX -= 1;
			maxY -= 1;
			// Every cell in the bounds is probed for a flow file, so absurd bounds would never finish.
			constexpr std::int32_t kRadius = kMaxCells / 2;
			if (minX < -kRadius || minY < -kRadius || maxX > kRadius || maxY > kRadius) {
				logger::warn("[Water] Flow map: Tamriel's bounds ({},{} to {},{} cells) are implausible, a plugin edits them; clamping to +-{}", minX, minY, maxX, maxY,
					kRadius);
				minX = std::max(minX, -kRadius);
				minY = std::max(minY, -kRadius);
				maxX = std::min(maxX, kRadius);
				maxY = std::min(maxY, kRadius);
			}

			logger::info("[Water] Step: Reading flow textures. If the game hangs here: a plugin widens Tamriel's bounds (see the clamping warning), or a Textures\\Water\\skyrim.esm flow texture can't be read");
			struct Cell
			{
				std::int32_t x = 0, y = 0;
				Texels texels;
			};
			std::vector<Cell> cells;
			std::int32_t mapMinX = INT_MAX, mapMinY = INT_MAX, mapMaxX = INT_MIN, mapMaxY = INT_MIN;
			for (auto y = minY; y < maxY; ++y)
				for (auto x = minX; x < maxX; ++x) {
					auto texels = ReadCell(x, y);
					if (texels.empty())
						continue;
					mapMinX = std::min(mapMinX, x);
					mapMinY = std::min(mapMinY, y);
					mapMaxX = std::max(mapMaxX, x);
					mapMaxY = std::max(mapMaxY, y);
					cells.push_back({ x, y, std::move(texels) });
				}
			if (cells.empty()) {
				logger::error("[Water] Flow map: the game has no flow textures, so its rivers do not flow");
				return std::nullopt;
			}

			Map map{ .grid = { .width = mapMaxX - mapMinX + 1, .height = mapMaxY - mapMinY + 1, .offsetX = -mapMinX, .offsetY = -mapMinY } };
			const auto& grid = map.grid;
			map.words.resize(static_cast<std::size_t>(grid.width) * static_cast<std::size_t>(grid.height));
			std::map<Texels, std::uint32_t> tiles;
			for (auto& cell : cells) {
				if (std::ranges::all_of(cell.texels, [](std::uint32_t a_texel) { return a_texel == 0; }))
					continue;
				const auto [tile, added] = tiles.try_emplace(std::move(cell.texels), static_cast<std::uint32_t>(map.words.size()));
				if (added)
					map.words.insert(map.words.end(), tile->first.begin(), tile->first.end());
				const auto row = grid.height - 1 - (cell.y + grid.offsetY);
				map.words[static_cast<std::size_t>(row) * static_cast<std::size_t>(grid.width) + static_cast<std::size_t>(cell.x + grid.offsetX)] = tile->second;
			}
			if (!Valid(map)) {
				logger::error("[Water] Flow map: {}x{} cells with {} tiles are more than the map can hold", grid.width, grid.height, tiles.size());
				return std::nullopt;
			}
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
			logger::info("[Water] Flow map: made in {} ms from {} flow textures, {} of them different, {}x{} cells", ms, cells.size(), tiles.size(), grid.width, grid.height);
			return map;
		}
	}

	void Setup()
	{
		auto& buffer = MapBuffer();
		if (buffer)
			return;
		buffer = std::make_unique<GraphResources::StructuredBuffer>(StructuredBufferDesc<std::uint32_t>(1, false), 1, "Water::FlowMap",
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .versioned = true });
		PublishedResources::Publish(kId, *buffer);
	}

	void Load()
	{
		const auto& buffer = MapBuffer();
		if (!buffer)
			return;
		const auto identity = UnifiedWater::CacheIdentity();
		logger::info("[Water] Step: Reading the flow map. If the game hangs here: file access to the Community Shaders folder is blocked (mod manager virtual file system or antivirus)");
		auto map = ReadFile(identity);
		if (!map) {
			map = Generate();
			if (!map)
				return;
			if (WriteFile(*map, identity))
				RemoveOldFiles();
		}
		const auto bytes = std::as_bytes(std::span(map->words));
		RenderGraph::Frame::Revision::PublishBuffer(buffer->BufferVersions(), static_cast<std::uint32_t>(map->words.size()), { bytes.begin(), bytes.end() },
			std::make_shared<const Grid>(map->grid));
		logger::info("[Water] Flow map: {}x{} cells, {:.1f} MB", map->grid.width, map->grid.height, static_cast<double>(bytes.size()) / (1024.0 * 1024.0));
	}

	Grid Current()
	{
		const auto& buffer = MapBuffer();
		const auto version = buffer ? buffer->BufferVersions()->Current() : nullptr;
		return version && version->owner ? *static_cast<const Grid*>(version->owner.get()) : Grid{};
	}

	void RemoveFile()
	{
		std::error_code ec;
		std::filesystem::remove(FilePath(), ec);
		if (ec)
			logger::warn("[Water] Flow map: cannot remove its file: {}", ec.message());
	}
}
