#include "TerrainHeightMap.h"

#include <DirectXTex.h>
#include <pystring/pystring.h>

#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/TerrainShadowsPasses.h"
#include "Globals.h"
#include "Snapshot/Publication.h"
#include "Util.h"

namespace
{
	/** @brief The frame's land worldspace editor ID, empty for none. Valid while the adopted snapshot is. */
	const std::string& FrameLandWorldspace()
	{
		static const std::string none;
		const auto* frame = Snapshot::CurrentBlock<TerrainShadows::Block>();
		return frame ? frame->landWorldspace : none;
	}
}

void TerrainHeightMap::ParseHeightmapPath(std::filesystem::path p, bool xlodgen_style)
{
	auto filename = p.filename();
	if (filename.extension() != ".dds")
		return;
	logger::debug("Found dds: {}", filename.string());

	auto splitstr = pystring::split(filename.stem().string(), ".");
	if (splitstr.size() != (xlodgen_style ? 9 : 10)) {
		logger::debug("{} has incorrect number ({}) of fields", filename.string(), splitstr.size());
		return;
	}

	bool middle_check = xlodgen_style ? ((splitstr[1] == "Terrain") && (splitstr[2] == "HeightMap")) : (splitstr[1] == "HeightMap");
	if (middle_check) {
		Metadata metadata;
		try {
			if (xlodgen_style) {
				metadata.worldspace = splitstr[0];
				metadata.pos0.x = std::stoi(splitstr[3]) * 4096.f;
				metadata.pos1.y = std::stoi(splitstr[4]) * 4096.f;
				metadata.pos1.x = (static_cast<float>(std::stoi(splitstr[5])) + 1.f) * 4096.f;
				metadata.pos0.y = (static_cast<float>(std::stoi(splitstr[6])) + 1.f) * 4096.f;
				metadata.pos0.z = -32767 * 8.f;
				metadata.pos1.z = 32767 * 8.f;
				metadata.zRange.x = std::stoi(splitstr[7]) * 8.f;
				metadata.zRange.y = std::stoi(splitstr[8]) * 8.f;
			} else {
				metadata.worldspace = splitstr[0];
				metadata.pos0.x = std::stoi(splitstr[2]) * 4096.f;
				metadata.pos1.y = std::stoi(splitstr[3]) * 4096.f;
				metadata.pos1.x = (static_cast<float>(std::stoi(splitstr[4])) + 1.f) * 4096.f;
				metadata.pos0.y = (static_cast<float>(std::stoi(splitstr[5])) + 1.f) * 4096.f;
				metadata.pos0.z = std::stoi(splitstr[6]) * 8.f;
				metadata.pos1.z = std::stoi(splitstr[7]) * 8.f;
				metadata.zRange.x = std::stoi(splitstr[8]) * 8.f;
				metadata.zRange.y = std::stoi(splitstr[9]) * 8.f;
			}
		} catch (std::exception& e) {
			logger::debug("Failed to parse {}. Error: {}", filename.string(), e.what());
			return;
		}

		if (!(metadata.pos0.x < metadata.pos1.x) || !(metadata.pos1.y < metadata.pos0.y) ||
			metadata.pos0.z == metadata.pos1.z || !(metadata.zRange.x < metadata.zRange.y)) {
			logger::warn("Skipping height map {}: invalid coordinate spans", filename.string());
			return;
		}

		metadata.dir = p.parent_path().wstring();
		metadata.filename = filename.string();

		if (heightmaps.contains(metadata.worldspace))
			logger::warn("{} has more than one height maps!", metadata.worldspace);
		heightmaps[metadata.worldspace] = metadata;

		logger::info("{} loaded.", filename.string());
	} else
		logger::debug("{} has unknown type ({})", filename.string(), splitstr[1]);
}

void TerrainHeightMap::Discover()
{
	if (discovered)
		return;
	discovered = true;

	logger::debug("Listing xLODGen height maps...");
	{
		std::filesystem::path texture_dir{ L"Data\\textures\\Terrain\\" };
		std::error_code ec;
		for (auto const& dir_entry : std::filesystem::directory_iterator{ texture_dir, ec }) {
			auto dir_path = dir_entry.path();
			if (!std::filesystem::is_directory(dir_path, ec))
				continue;

			for (auto const& sub_dir_entry : std::filesystem::directory_iterator{ dir_path, ec })
				ParseHeightmapPath(sub_dir_entry.path(), true);
		}
	}

	logger::debug("Listing height maps...");
	{
		std::filesystem::path texture_dir{ L"Data\\textures\\heightmaps\\" };
		std::error_code ec;
		for (auto const& dir_entry : std::filesystem::directory_iterator{ texture_dir, ec })
			ParseHeightmapPath(dir_entry.path(), false);
	}
}

bool TerrainHeightMap::IsReady() const
{
	const auto& worldspace = FrameLandWorldspace();
	return !worldspace.empty() && cachedHeightmap && cachedHeightmap->worldspace == worldspace;
}

void TerrainHeightMap::LoadForCurrentWorldspace()
{
	const std::string& worldspace_name = FrameLandWorldspace();
	if (worldspace_name.empty()) {
		lastWorldspace.clear();
		return;
	}

	const bool enteredWorldspace = worldspace_name != lastWorldspace;
	lastWorldspace = worldspace_name;
	// The read is of a worldspace the player left.
	if (enteredWorldspace)
		read.Cancel();

	// Keep the previous world's map cached when no replacement exists.
	if (!heightmaps.contains(worldspace_name))
		return;

	if (cachedHeightmap && cachedHeightmap->worldspace == worldspace_name)
		return;

	auto& target = heightmaps[worldspace_name];

	// Retry a failed file once per worldspace entry instead of every frame.
	if (enteredWorldspace)
		target.loadFailed = false;

	if (const auto done = read.Take()) {
		const auto* mip0 = *done ? (*done)->GetImage(0, 0, 0) : nullptr;
		if (mip0 && TerrainShadowsPasses::Get().SetHeightmap(*mip0)) {
			width = static_cast<uint32_t>(mip0->width);
			height = static_cast<uint32_t>(mip0->height);
			cachedHeightmap = &target;
			return;
		}
		logger::error("Height map {} could not be taken", target.filename);
		target.loadFailed = true;
	}
	if (read.Pending() || target.loadFailed)
		return;

	logger::debug("Loading height map...");
	static auto* lane = new Util::FileLane("terrain height map");
	read.Start(*lane, [path = std::filesystem::path{ target.dir } / target.filename, name = target.filename]() -> std::shared_ptr<const DirectX::ScratchImage> {
		auto image = std::make_shared<DirectX::ScratchImage>();
		if (const HRESULT hr = DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, *image); FAILED(hr)) {
			logger::error("Height map {} could not be read (0x{:08X})", name, static_cast<uint32_t>(hr));
			return nullptr;
		}
		return image;
	});
}

float3 TerrainHeightMap::GetScale() const
{
	if (!cachedHeightmap)
		return {};

	const auto invScale = cachedHeightmap->pos1 - cachedHeightmap->pos0;
	return { 1.f / invScale.x, 1.f / invScale.y, 1.f / invScale.z };
}

float2 TerrainHeightMap::GetOffset() const
{
	if (!cachedHeightmap)
		return {};

	// Texel centres lie on terrain vertices anchored at the south-west corner.
	const auto scale = GetScale();
	const float2 halfTexel = width && height ? float2{ 0.5f / width, -0.5f / height } : float2{};
	return float2{ -cachedHeightmap->pos0.x * scale.x, -cachedHeightmap->pos0.y * scale.y } + halfTexel;
}

float2 TerrainHeightMap::GetPosRange() const
{
	return cachedHeightmap ? float2{ cachedHeightmap->pos0.z, cachedHeightmap->pos1.z } : float2{};
}

float2 TerrainHeightMap::GetZRange() const
{
	return cachedHeightmap ? cachedHeightmap->zRange : float2{};
}
