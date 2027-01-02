#include "LodTerrain.h"

#include <DirectXTex.h>
#include <bit>

#include "EngineFixes/LandscapeSeamsFix.h"
#include "Features/ExtendedMaterials/TerrainVTPasses.h"
#include "Globals.h"
#include "State.h"
#include "TruePBR.h"
#include "Util.h"
#include "Utils/FormReload.h"
#include "Utils/HeldBytes.h"

namespace
{
	constexpr double kCellUnits = 4096.0;  // EM_LOD_TERRAIN_CELL_UNITS
	constexpr uint32_t kQuadGrid = LodTerrain::kQuadVertices * LodTerrain::kQuadVertices;
	/// Engine limit: the base texture and five additional layers per quad.
	constexpr uint32_t kAdditionalLayers = LodTerrain::kLayers - 1;
	constexpr uint8_t kNoSlice = 0xFF;
	/// Palette height of a layer without relief (EM_TERRAIN_NEUTRAL_HEIGHT).
	constexpr uint8_t kNeutralHeight = 128;
	/// Alpha of a diffuse that stores no height.
	constexpr uint8_t kOpaqueAlpha = 255;
	/// Palette key of the engine's default land texture, which is not a form (its form ID is 0).
	constexpr RE::FormID kDefaultLandTexture = 0xFFFFFFFF;

	/// Key of a data slot no cell uses: cell (-32768, -32768).
	constexpr uint32_t kNoCell = 0x80008000;

	constexpr uint32_t Tag(const char (&s)[5])
	{
		return static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8) | (static_cast<uint32_t>(s[2]) << 16) | (static_cast<uint32_t>(s[3]) << 24);
	}

	template <class... Ts>
	struct Overloaded : Ts...
	{
		using Ts::operator()...;
	};

	/** @brief Lowercase, backslashed path under Data, as BSResourceNiBinaryStream expects, for a texture set path. */
	std::string TexturePath(std::string_view path)
	{
		std::string result(path);
		std::ranges::transform(result, result.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
		if (result.starts_with("data\\"))
			result.erase(0, 5);
		if (!result.starts_with("textures\\"))
			result.insert(0, "textures\\");
		return result;
	}

	/**
	 * @brief Decodes a texture set texture to kPaletteResolution^2 RGBA8 with kPaletteMips mips, packed
	 * largest first. Texel values stay as stored (the shader decodes them like the layer itself).
	 * @return Empty on any failure.
	 */
	std::vector<uint8_t> DecodeTexture(const char* setPath)
	{
		const std::string path = TexturePath(setPath);
		auto fail = [&](const char* stage) {
			logger::warn("[Extended Materials] LOD terrain cannot {} {}; LOD land keeps its LOD diffuse there", stage, path);
			return std::vector<uint8_t>{};
		};
		RE::BSResourceNiBinaryStream stream(path);
		if (!stream.good())
			return fail("open");
		std::vector<uint8_t> bytes(stream.stream->totalSize);
		if (bytes.empty() || !stream.read(bytes.data(), static_cast<uint32_t>(bytes.size())))
			return fail("read");

		DirectX::ScratchImage source;
		if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, source)))
			return fail("load");
		const auto& metadata = source.GetMetadata();
		size_t mip = 0;
		while (mip + 1 < metadata.mipLevels && std::max(metadata.width >> mip, metadata.height >> mip) > LodTerrain::kPaletteResolution)
			++mip;
		const auto& image = *source.GetImage(mip, 0, 0);
		const DXGI_FORMAT format = DirectX::IsSRGB(image.format) ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;

		// Never WIC: it needs COM, which the lane's threads do not initialise.
		constexpr auto kFilter = DirectX::TEX_FILTER_DEFAULT | DirectX::TEX_FILTER_FORCE_NON_WIC;
		DirectX::ScratchImage decoded;
		const DirectX::Image* top = &image;
		// Convert rejects a source already in the target format.
		if (image.format != format) {
			const HRESULT decodeResult = DirectX::IsCompressed(image.format) ? DirectX::Decompress(image, format, decoded) :
			                                                                   DirectX::Convert(image, format, kFilter, 0.5f, decoded);
			if (FAILED(decodeResult))
				return fail("decode");
			top = decoded.GetImage(0, 0, 0);
		}

		DirectX::ScratchImage resized;
		if (top->width != LodTerrain::kPaletteResolution || top->height != LodTerrain::kPaletteResolution) {
			if (FAILED(DirectX::Resize(*top, LodTerrain::kPaletteResolution, LodTerrain::kPaletteResolution, kFilter, resized)))
				return fail("resize");
			top = resized.GetImage(0, 0, 0);
		}
		DirectX::ScratchImage mips;
		if (FAILED(DirectX::GenerateMipMaps(*top, kFilter, LodTerrain::kPaletteMips, mips)))
			return fail("mip");

		std::vector<uint8_t> pixels;
		for (size_t level = 0; level < LodTerrain::kPaletteMips; ++level) {
			const auto& m = *mips.GetImage(level, 0, 0);
			const size_t rowBytes = m.width * 4;
			for (size_t row = 0; row < m.height; ++row)
				pixels.insert(pixels.end(), m.pixels + row * m.rowPitch, m.pixels + row * m.rowPitch + rowBytes);
		}
		return pixels;
	}

	/**
	 * @brief Compresses mips packed as DecodeTexture packs them to BC3, packed the same way.
	 * @return Empty on failure.
	 */
	std::vector<uint8_t> CompressMips(std::vector<uint8_t>& pixels, DirectX::TEX_COMPRESS_FLAGS flags)
	{
		std::array<DirectX::Image, LodTerrain::kPaletteMips> mips;
		uint8_t* level = pixels.data();
		for (size_t mip = 0; mip < mips.size(); ++mip) {
			const size_t side = LodTerrain::kPaletteResolution >> mip;
			mips[mip] = { side, side, DXGI_FORMAT_R8G8B8A8_UNORM, side * 4, side * side * 4, level };
			level += side * side * 4;
		}
		DirectX::TexMetadata metadata{};
		metadata.width = LodTerrain::kPaletteResolution;
		metadata.height = LodTerrain::kPaletteResolution;
		metadata.depth = 1;
		metadata.arraySize = 1;
		metadata.mipLevels = mips.size();
		metadata.format = DXGI_FORMAT_R8G8B8A8_UNORM;
		metadata.dimension = DirectX::TEX_DIMENSION_TEXTURE2D;
		DirectX::ScratchImage compressed;
		if (FAILED(DirectX::Compress(mips.data(), mips.size(), metadata, DXGI_FORMAT_BC3_UNORM, flags, DirectX::TEX_THRESHOLD_DEFAULT, compressed))) {
			logger::warn("[Extended Materials] LOD terrain cannot compress a layer; LOD land keeps its LOD diffuse there");
			return {};
		}
		return { compressed.GetPixels(), compressed.GetPixels() + compressed.GetPixelsSize() };
	}

	/** @brief The specular exponent of `landTexture`, or of the land texture `textureSet` belongs to when a seasonal swap gave it. */
	uint8_t GetSpecularExponent(const RE::TESLandTexture* landTexture, const RE::BGSTextureSet* textureSet)
	{
		if (textureSet != landTexture->textureSet) {
			for (const auto* candidate : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::TESLandTexture>()) {
				if (candidate && candidate->textureSet == textureSet)
					return static_cast<uint8_t>(candidate->specularExponent);
			}
		}
		return static_cast<uint8_t>(landTexture->specularExponent);
	}

	/**
	 * @brief Decodes a layer for the palette: its diffuse, then its normal map (gloss in alpha; flat with no
	 * gloss when the set has none), as CompressMips packs them.
	 * @param textureSet The land texture's set after any seasonal swap.
	 * @param specularExponent Receives the layer's specular power, as loaded terrain's IsSpecPower takes it.
	 * @param pbr Receives a TruePBR set's RMAOS as loaded TruePBR land scales it, (roughness scale, 1, 1, specular
	 * level) times its RMAOS map's smallest mip (white without one, as the landscape material defaults); 0 for a legacy set.
	 * @return Empty when the diffuse or the compression fails.
	 */
	std::vector<uint8_t> DecodeLayer(RE::FormID landTextureID, const RE::TESLandTexture* landTexture, RE::BGSTextureSet* textureSet, uint8_t& specularExponent, float4& pbr)
	{
		const char* diffusePath = textureSet ? textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		if (!diffusePath || !*diffusePath) {
			logger::warn("[Extended Materials] LOD terrain has no diffuse for land texture {:08X} (form {}, texture set {})", landTextureID, landTexture != nullptr, textureSet != nullptr);
			return {};
		}
		auto pixels = DecodeTexture(diffusePath);
		if (pixels.empty())
			return {};
		// The diffuse alpha is the layer's height for the bake's height blend. A PBR set's height is its displacement
		// map (slot 3) scaled about 0.5 by displacementScale, and 0.5 (no relief) without one, as loaded terrain reads it.
		// A legacy diffuse opaque down to its 1x1 mip holds no height either (TerrainColorHeight).
		// shortcut: Terrain Helper displacement maps of legacy sets are not read; the diffuse alpha stands in.
		pbr = float4{};
		if (const auto* pbrData = globals::features::truePBR.GetPBRTextureSetData(textureSet)) {
			const char* heightPath = textureSet->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(3));
			const auto height = heightPath && *heightPath ? DecodeTexture(heightPath) : std::vector<uint8_t>{};
			for (size_t i = 3; i < pixels.size(); i += 4)
				pixels[i] = height.size() == pixels.size() ? static_cast<uint8_t>(std::clamp(128.0f + (height[i - 3] - 128.0f) * pbrData->displacementScale, 0.0f, 255.0f)) : kNeutralHeight;

			const char* rmaosPath = textureSet->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(5));
			const auto rmaos = rmaosPath && *rmaosPath ? DecodeTexture(rmaosPath) : std::vector<uint8_t>{};
			// The last 4 bytes are the 1x1 mip: the map's box-filtered mean.
			const float4 mean = rmaos.size() >= 4 ? float4(rmaos[rmaos.size() - 4], rmaos[rmaos.size() - 3], rmaos[rmaos.size() - 2], rmaos[rmaos.size() - 1]) / 255.0f : float4(1.0f, 1.0f, 1.0f, 1.0f);
			pbr = mean * float4(pbrData->roughnessScale, 1.0f, 1.0f, pbrData->specularLevel);
		} else if (pixels.back() == kOpaqueAlpha) {
			for (size_t i = 3; i < pixels.size(); i += 4)
				pixels[i] = kNeutralHeight;
		}
		specularExponent = GetSpecularExponent(landTexture, textureSet);

		const char* normalPath = textureSet->GetTexturePath(RE::BSTextureSet::Texture::kNormal);
		auto normal = normalPath && *normalPath ? DecodeTexture(normalPath) : std::vector<uint8_t>{};
		if (normal.empty()) {
			normal.resize(pixels.size());
			for (size_t i = 0; i < normal.size(); i += 4) {
				normal[i] = 128;
				normal[i + 1] = 128;
				normal[i + 2] = 255;
				normal[i + 3] = 0;
			}
		}
		auto packed = CompressMips(pixels, DirectX::TEX_COMPRESS_DEFAULT);
		// A normal's channels weigh the same, unlike a colour's.
		const auto packedNormal = CompressMips(normal, DirectX::TEX_COMPRESS_UNIFORM);
		if (packed.empty() || packedNormal.empty())
			return {};
		packed.insert(packed.end(), packedNormal.begin(), packedNormal.end());
		return packed;
	}

	/**
	 * @brief Reads the LAND form `file` is positioned on. `original` maps its form IDs.
	 * The seek leaves the form decompressed and its first subrecord current (as WaterCache reads it).
	 */
	bool ReadLandForm(RE::TESFile* original, RE::TESFile* file, auto& out)
	{
		using Layer = std::remove_reference_t<decltype(out.quads[0].layers[0])>;
		Layer* current = nullptr;
		std::vector<uint8_t> buffer;
		do {
			const uint32_t type = file->GetCurrentSubRecordType();
			const uint32_t size = file->GetCurrentSubRecordSize();
			if (type == Tag("VHGT")) {
				// offset f32, then 33 x 33 int8 deltas: down the first column, then along each row; units of 8
				struct
				{
					float offset;
					int8_t deltas[33 * 33];
				} vhgt{};
				if (size >= sizeof(vhgt) && file->ReadData(&vhgt, sizeof(vhgt))) {
					float rowStart = vhgt.offset;
					for (size_t y = 0; y < 33; ++y) {
						rowStart += vhgt.deltas[y * 33];
						float height = rowStart;
						for (size_t x = 0; x < 33; ++x) {
							if (x != 0)
								height += vhgt.deltas[y * 33 + x];
							out.heights[y * 33 + x] = height * 8.0f;
						}
					}
				}
			} else if (type == Tag("VCLR")) {
				if (size == out.colors.size())
					out.hasColors = file->ReadData(out.colors.data(), size);
			} else if (type == Tag("BTXT") || type == Tag("ATXT")) {
				struct
				{
					uint32_t texture;
					uint8_t quadrant;
					uint8_t unused;
					uint16_t layer;
				} header{};
				static_assert(sizeof(header) == 8);
				current = nullptr;
				if (size < sizeof(header) || !file->ReadData(&header, sizeof(header)) || header.quadrant > 3)
					continue;
				const RE::FormID texture = header.texture ? original->GetRuntimeFormID(header.texture) : 0;
				auto& quad = out.quads[header.quadrant];
				if (type == Tag("BTXT")) {
					quad.base = texture;
				} else {
					quad.layers.push_back({ texture, header.layer, {} });
					current = &quad.layers.back();
				}
			} else if (type == Tag("VTXT") && current) {
				buffer.resize(size);
				if (!file->ReadData(buffer.data(), size))
					continue;
				// position u16 (row * 17 + column, row 0 south), unused u16, opacity f32
				for (size_t entry = 0; entry + 8 <= buffer.size(); entry += 8) {
					uint16_t position;
					float opacity;
					std::memcpy(&position, buffer.data() + entry, sizeof(position));
					std::memcpy(&opacity, buffer.data() + entry + 4, sizeof(opacity));
					// shortcut: opacity * 255 per layer with the base taking the rest, as LandscapeSeamsFix reads
					// loadedData; verify against a loaded cell's percents if layers look too strong.
					if (position < kQuadGrid)
						current->weight[position] = static_cast<uint8_t>(std::clamp(std::lround(opacity * 255.0f), 0l, 255l));
				}
			}
		} while (file->SeekNextSubrecord());
		return true;
	}
}

LodTerrain::LodTerrain(TerrainVTPasses::Writes& a_writes, TerrainVTPasses::Writes& a_constants, std::function<void()> a_wake) :
	writes(a_writes), constantWrites(a_constants), wake(std::move(a_wake))
{
	// The data's first contents are unloaded texels (TerrainVTPasses::Setup).
	lane = std::make_unique<RenderGraph::Frame::JobLane<Request>>(RenderGraph::Frame::LaneDesc{ .name = "ExtendedMaterials.LodTerrain", .taskClass = RenderGraph::Frame::Executor::Streaming },
		[this](Request& a_request) { Run(a_request); });
}

void LodTerrain::Post(Request request)
{
	lane->Post(std::move(request));
}

RE::TESWorldSpace* LodTerrain::CurrentLandWorldSpace()
{
	auto* player = RE::PlayerCharacter::GetSingleton();
	auto* parentCell = player ? player->GetParentCell() : nullptr;
	if (!parentCell || parentCell->IsInteriorCell())
		return nullptr;
	auto* tes = RE::TES::GetSingleton();
	return tes ? Util::GetLandDataWorldspace(tes->GetRuntimeData2().worldSpace) : nullptr;
}

std::vector<uint32_t> LodTerrain::UnloadedTexels(size_t texels)
{
	std::vector<uint32_t> out(texels * 4, 0u);
	for (size_t i = 0; i < out.size(); i += 4) {
		out[i] = kNoCell;
		out[i + 2] = std::bit_cast<uint32_t>(-std::numeric_limits<float>::max());
	}
	return out;
}

void LodTerrain::WriteData(const D3D11_BOX* a_box, const void* a_bytes, uint32_t a_rowPitch)
{
	writes.WriteTexture(TerrainVTPasses::Target::LodData, 0, 0, a_box, a_bytes, a_rowPitch);
}

void LodTerrain::WriteConstants()
{
	constantWrites.WriteLodConstants(std::as_bytes(std::span(&cbData, 1)));
}

void LodTerrain::ClearData()
{
	// The quad texels alone: they hold the keys. The vertices are written with a cell's quads.
	constexpr uint32_t width = kCells * 4, height = kCells * 2, row = kCells * kSlotTexels;
	auto texels = UnloadedTexels(static_cast<size_t>(width) * height);
	const D3D11_BOX box{ 0, row, 0, width, row + height, 1 };
	WriteData(&box, texels.data(), width * 16);
}

void LodTerrain::ClearSlot(int32_t x, int32_t y)
{
	const uint32_t slot[2] = { static_cast<uint32_t>(x & (kCells - 1)), static_cast<uint32_t>(y & (kCells - 1)) };
	const auto texels = UnloadedTexels(4 * 2);
	const uint32_t quadRow = kCells * kSlotTexels + slot[1] * 2;
	const D3D11_BOX quadBox{ slot[0] * 4, quadRow, 0, slot[0] * 4 + 4, quadRow + 2, 1 };
	WriteData(&quadBox, texels.data(), 4 * 16);
}

void LodTerrain::SetHiddenQuads(const std::vector<LandCell>& a_cells)
{
	std::memset(cbData.HiddenQuads, 0, sizeof(cbData.HiddenQuads));
	for (const auto& cell : a_cells) {
		// The grid follows the player and the window the camera: a cell outside the window would wrap onto another's slot.
		if (cell.x < corner[0] || cell.x >= corner[0] + kCells || cell.y < corner[1] || cell.y >= corner[1] + kCells)
			continue;
		const auto slotX = static_cast<uint32_t>(cell.x & (kCells - 1));
		cbData.HiddenQuads[cell.y & (kCells - 1)][slotX / kHiddenCellsPerWord] |= static_cast<uint32_t>(cell.hiddenQuads) << (slotX % kHiddenCellsPerWord * 4);
	}
}

void LodTerrain::Pump()
{
	results.Drain([this](Job&& a_job) {
		inFlight -= std::holds_alternative<CellJob>(a_job) ? 1 : 0;
		ready.push_back(std::move(a_job));
	});
	// Results nobody uploads yet hold the reads back too.
	while (inFlight < kLoadsInFlight && !waiting.empty() && ready.size() < 4 * kLoadsInFlight) {
		const LoadRequest request = waiting.front();
		waiting.pop_front();
		// Its window moved on.
		if (const auto found = cells.find(Key(request.x, request.y)); found == cells.end() || found->second.id != request.id)
			continue;
		else
			// Asked for once: a second result would hold the cell's palette slices for good.
			found->second.state = CellState::Reading;
		++inFlight;
		Post(request);
	}
}

void LodTerrain::Update(const View& a_view, const std::vector<LandCell>& a_cells)
{
	if (a_view.world != world || a_view.worldSpace != worldSpace) {
		world = a_view.world;
		worldSpace = a_view.worldSpace;
		placed = false;
		cells.clear();
		waiting.clear();
		// Slots are keyed by cell coordinates only, so the previous world's cells would read as this world's
		// until replaced, and a cell with no LAND here never replaces its slot.
		ClearData();
		Post(ResetRequest{ worldSpace });
	}

	if (worldSpace) {
		const auto& eye = a_view.eye;
		const int32_t eyeCell[2] = { static_cast<int32_t>(std::floor(eye.x / kCellUnits)), static_cast<int32_t>(std::floor(eye.y / kCellUnits)) };
		if (!placed || std::abs(eyeCell[0] - (corner[0] + kCells / 2)) > kRecentreCells || std::abs(eyeCell[1] - (corner[1] + kCells / 2)) > kRecentreCells) {
			corner[0] = eyeCell[0] - kCells / 2;
			corner[1] = eyeCell[1] - kCells / 2;
			placed = true;
			for (auto it = cells.begin(); it != cells.end();) {
				const int32_t x = static_cast<int16_t>(it->first & 0xFFFF);
				const int32_t y = static_cast<int16_t>(it->first >> 16);
				if (x >= corner[0] && x < corner[0] + kCells && y >= corner[1] && y < corner[1] + kCells) {
					++it;
					continue;
				}
				if (it->second.state == CellState::Loaded) {
					// Its key would stay readable after the worker reuses its palette slices for another cell.
					ClearSlot(x, y);
					Post(ReleaseRequest{ it->second.id });
				}
				it = cells.erase(it);
			}

			// Nearest cells first.
			static const auto order = [] {
				std::vector<std::pair<int32_t, int32_t>> offsets;
				for (int32_t y = 0; y < kCells; ++y)
					for (int32_t x = 0; x < kCells; ++x)
						offsets.emplace_back(x, y);
				std::ranges::sort(offsets, {}, [](const auto& o) {
					const int32_t dx = o.first - kCells / 2, dy = o.second - kCells / 2;
					return dx * dx + dy * dy;
				});
				return offsets;
			}();
			// The cells not read yet are asked for in the order of the new window.
			waiting.clear();
			for (const auto& [ox, oy] : order) {
				const int32_t x = corner[0] + ox, y = corner[1] + oy;
				const auto [cell, added] = cells.try_emplace(Key(x, y), CellEntry{ nextId, CellState::Waiting });
				if (added)
					++nextId;
				if (cell->second.state == CellState::Waiting)
					waiting.push_back({ cell->second.id, x, y });
			}
		}

		// Absolute: posAdjust here is not the camera the draws use, which the shader adds itself.
		cbData.Window = float4(static_cast<float>(corner[0] * kCellUnits), static_cast<float>(corner[1] * kCellUnits), 1.0f, 0.0f);
		cbData.Cell[0] = corner[0];
		cbData.Cell[1] = corner[1];
		SetHiddenQuads(a_cells);
	} else {
		cbData.Window.z = 0.0f;
	}
	cbData.Window.w = a_view.heightBlending ? 1.0f : 0.0f;
	Pump();

	// In order: a cell's palette slices come before the cell.
	uint32_t cellUploads = 0, paletteUploads = 0;
	while (!ready.empty() && cellUploads < kCellUploadsPerFrame) {
		if (auto* paletteJob = std::get_if<PaletteJob>(&ready.front())) {
			if (paletteUploads++ == kPaletteUploadsPerFrame)
				break;
			Upload(*paletteJob);
		} else {
			Upload(std::get<CellJob>(ready.front()));
			++cellUploads;
		}
		ready.pop_front();
	}
	Pump();
	// After the uploads, whose specular rows go up with them.
	WriteConstants();
}

void LodTerrain::Upload(PaletteJob& job)
{
	size_t offset = 0;
	for (uint32_t layer = 0; layer < kPaletteLayers; ++layer) {
		for (uint32_t mip = 0; mip < kPaletteMips; ++mip) {
			const uint32_t blocks = std::max((kPaletteResolution >> mip) / 4, 1u);
			writes.WriteTexture(TerrainVTPasses::Target::LodPalette, mip, job.slice * kPaletteLayers + layer, nullptr, job.pixels.data() + offset, blocks * 16);
			offset += static_cast<size_t>(blocks) * blocks * 16;
		}
	}
	(&cbData.SpecPower[job.slice / 4].x)[job.slice % 4] = job.specularExponent;
	cbData.Pbr[job.slice] = job.pbr;
}

void LodTerrain::Upload(CellJob& job)
{
	const auto found = cells.find(Key(job.x, job.y));
	if (found == cells.end() || found->second.id != job.id || found->second.state == CellState::Loaded) {
		// The window left this cell, or it was requested again since.
		Post(ReleaseRequest{ job.id });
		return;
	}
	found->second.state = CellState::Loaded;
	if (!job.hasLand)
		return;

	const uint32_t slot[2] = { static_cast<uint32_t>(job.x & (kCells - 1)), static_cast<uint32_t>(job.y & (kCells - 1)) };
	// Vertices before the quads: the quad texels carry the key that makes the slot readable.
	const D3D11_BOX vertexBox{ slot[0] * kSlotTexels, slot[1] * kSlotTexels, 0, (slot[0] + 1) * kSlotTexels, (slot[1] + 1) * kSlotTexels, 1 };
	WriteData(&vertexBox, job.vertices.data(), kSlotTexels * 16);
	const uint32_t quadRow = kCells * kSlotTexels + slot[1] * 2;
	const D3D11_BOX quadBox{ slot[0] * 4, quadRow, 0, slot[0] * 4 + 4, quadRow + 2, 1 };
	WriteData(&quadBox, job.quads.data(), 4 * 16);
	uploadedCells.emplace_back(job.x, job.y);
}

std::vector<std::pair<int32_t, int32_t>> LodTerrain::TakeUploadedCells()
{
	return std::exchange(uploadedCells, {});
}

void LodTerrain::Finish(Job a_job)
{
	const bool cell = std::holds_alternative<CellJob>(a_job);
	results.Push(std::move(a_job));
	if (cell)
		wake();
}

void LodTerrain::Run(Request& a_request)
{
	std::visit(Overloaded{
				   [this](const LoadRequest& load) {
					   LandRecord land;
					   std::vector<uint8_t> acquired;
					   CellJob job{ load.id, load.x, load.y };
					   // While the game replaces its forms the cell has no land. All cells are read again after (ExtendedMaterials::FormsReloaded).
					   const Util::FormReload::Reading reading;
					   if (reading)
						   ForgetOldForms();
					   auto* space = reading && workerWorldSpace ? RE::TESForm::LookupByID<RE::TESWorldSpace>(workerWorldSpace) : nullptr;
					   if (space && ReadLand(space, load.x, load.y, land)) {
						   job = BuildCell(load, land, acquired);
						   cellRefs[load.id] = std::move(acquired);
					   }
					   Finish(std::move(job));
				   },
				   [this](const ReleaseRequest& release) { Release(release.id); },
				   [this](const ResetRequest& reset) {
					   workerWorldSpace = reset.worldSpace;
					   cellRefs.clear();
					   paletteRefs.fill(0);
				   } },
		a_request);
}

namespace
{
	Util::HeldBytes& PluginCopyBytes()
	{
		static Util::HeldBytes held("LOD terrain's open plugin files");
		return held;
	}
}

void LodTerrain::ForgetOldForms()
{
	const auto generation = Util::FormReload::Generation();
	if (std::exchange(formGeneration, generation) == generation)
		return;
	// Form IDs may name other textures now, and a duplicate resolves the IDs in its file by the load order it was opened in.
	cellRefs.clear();
	paletteRefs.fill(0);
	paletteOwner.fill(0);
	paletteSlots.clear();
	failedTextures.clear();
	for (const auto& [file, duplicate] : duplicates)
		if (duplicate)
			duplicate->CloseTES(true);
	PluginCopyBytes().Remove(std::exchange(duplicateBytes, 0));
	duplicates.clear();
}

bool LodTerrain::ReadLand(RE::TESWorldSpace* space, int32_t x, int32_t y, LandRecord& out)
{
	auto* files = space->sourceFiles.array;
	if (!files)
		return false;
	// Every file that edits the worldspace may override the cell's LAND; the last one wins, as in game.
	bool found = false;
	for (auto* file : *files) {
		if (!file)
			continue;
		auto [entry, added] = duplicates.try_emplace(file, nullptr);
		if (added) {
			// Kept open until the game loads its data again: a private handle, never the engine's own.
			auto* duplicate = file->Duplicate();
			if (duplicate && duplicate->OpenTES(RE::NiFile::OpenMode::kReadOnly, false)) {
				entry->second = duplicate;
				// Without a file of its own the copy reads the memory the engine holds the plugin in.
				const uint64_t bytes = duplicate->file ? duplicate->bufferAllocSize : 0;
				duplicateBytes += bytes;
				PluginCopyBytes().Add(bytes);
			} else {
				logger::warn("[Extended Materials] LOD terrain cannot open {}; its landscape edits are skipped", file->fileName);
			}
		}
		auto* duplicate = entry->second;
		if (!duplicate || !duplicate->SeekCell(space, x, y) || !duplicate->SeekLandscapeForCurrentCell())
			continue;
		LandRecord record;
		record.heights.fill(kNoHeight);
		if (ReadLandForm(file, duplicate, record)) {
			out = std::move(record);
			found = true;
		}
	}
	return found;
}

uint8_t LodTerrain::AcquireLayer(RE::FormID landTextureID, std::vector<uint8_t>& acquired)
{
	if (!landTextureID)
		return kNoSlice;
	const auto* landTexture = landTextureID == kDefaultLandTexture ? GetDefaultLandTexture() : RE::TESForm::LookupByID<RE::TESLandTexture>(landTextureID);
	auto* textureSet = landTexture ? Util::ResolveSeasonalSwap(landTexture->textureSet) : nullptr;
	const LayerKey key = (static_cast<LayerKey>(landTextureID) << 32) | (textureSet ? textureSet->GetFormID() : 0);
	if (const auto found = paletteSlots.find(key); found != paletteSlots.end()) {
		++paletteRefs[found->second];
		acquired.push_back(found->second);
		return found->second;
	}
	if (failedTextures.contains(key))
		return kNoSlice;

	// A slice no loaded cell uses, an empty one first.
	uint32_t slice = kPaletteSize;
	for (uint32_t i = 0; i < kPaletteSize; ++i) {
		if (paletteRefs[i] == 0 && (slice == kPaletteSize || paletteOwner[i] == 0))
			slice = i;
		if (slice != kPaletteSize && paletteOwner[slice] == 0)
			break;
	}
	// A full palette leaves the layer out of the blend.
	if (slice == kPaletteSize) {
		static bool warned = false;
		if (!std::exchange(warned, true))
			logger::warn("[Extended Materials] LOD terrain palette is full ({} layers); further layers keep the LOD diffuse", kPaletteSize);
		return kNoSlice;
	}

	uint8_t specularExponent = 0;
	float4 pbr;
	auto pixels = DecodeLayer(landTextureID, landTexture, textureSet, specularExponent, pbr);
	if (pixels.empty()) {
		failedTextures.insert(key);
		return kNoSlice;
	}
	if (paletteOwner[slice] != 0)
		paletteSlots.erase(paletteOwner[slice]);
	paletteOwner[slice] = key;
	paletteSlots[key] = static_cast<uint8_t>(slice);
	paletteRefs[slice] = 1;
	acquired.push_back(static_cast<uint8_t>(slice));
	Finish(PaletteJob{ slice, specularExponent, pbr, std::move(pixels) });
	return static_cast<uint8_t>(slice);
}

void LodTerrain::Release(uint64_t id)
{
	const auto found = cellRefs.find(id);
	if (found == cellRefs.end())
		return;
	for (const uint8_t slice : found->second) {
		if (paletteRefs[slice] > 0)
			--paletteRefs[slice];
	}
	cellRefs.erase(found);
}

LodTerrain::CellJob LodTerrain::BuildCell(const LoadRequest& request, const LandRecord& land, std::vector<uint8_t>& acquired)
{
	CellJob job{ request.id, request.x, request.y, true };
	job.vertices.assign(static_cast<size_t>(kSlotTexels) * kSlotTexels * 4, 0u);
	std::array<LandscapeSeamsFix::BorderQuad, 4> borders;
	const auto landTexture = [](RE::FormID id) { return id ? RE::TESForm::LookupByID<RE::TESLandTexture>(id) : GetDefaultLandTexture(); };

	for (uint32_t q = 0; q < 4; ++q) {
		const uint32_t qx = q & 1, qy = q >> 1;  // quadrant 0 south-west, 1 south-east, 2 north-west, 3 north-east
		const auto& quad = land.quads[q];

		std::vector<const LandRecord::Layer*> layers;
		for (const auto& layer : quad.layers)
			layers.push_back(&layer);
		std::ranges::stable_sort(layers, {}, [](const auto* layer) { return layer->order; });
		if (layers.size() > kAdditionalLayers)
			layers.resize(kAdditionalLayers);

		std::array<uint8_t, kLayers> slices;
		slices.fill(kNoSlice);
		// Texture 0 in BTXT or ATXT is the engine's default land texture, as LandscapeSeamsFix reads it.
		slices[0] = AcquireLayer(quad.base ? quad.base : kDefaultLandTexture, acquired);
		for (size_t i = 0; i < layers.size(); ++i)
			slices[i + 1] = AcquireLayer(layers[i]->texture ? layers[i]->texture : kDefaultLandTexture, acquired);
		borders[q].slots[0] = landTexture(quad.base);
		for (size_t i = 0; i < layers.size(); ++i)
			borders[q].slots[i + 1] = landTexture(layers[i]->texture);

		for (uint32_t row = 0; row < kQuadVertices; ++row) {
			for (uint32_t column = 0; column < kQuadVertices; ++column) {
				const uint32_t vertex = row * kQuadVertices + column;
				std::array<uint32_t, kLayers> weights{};
				uint32_t total = 0;
				for (size_t i = 0; i < layers.size(); ++i) {
					weights[i + 1] = layers[i]->weight[vertex];
					total += weights[i + 1];
				}
				weights[0] = total < 255 ? 255 - total : 0;
				if (row % (kQuadVertices - 1) == 0 || column % (kQuadVertices - 1) == 0) {
					for (uint32_t i = 0; i < kLayers; ++i)
						borders[q].border[i][LandscapeSeamsFix::PerimeterIndex(column, row)] = static_cast<uint8_t>(weights[i]);
				}

				uint32_t rgb565 = 0xFFFF;
				if (land.hasColors) {
					const size_t colorIndex = ((qy * 16 + row) * 33 + qx * 16 + column) * 3;
					rgb565 = ((land.colors[colorIndex] >> 3) << 11) | ((land.colors[colorIndex + 1] >> 2) << 5) | (land.colors[colorIndex + 2] >> 3);
				}

				const size_t texel = ((qy * kQuadVertices + row) * kSlotTexels + qx * kQuadVertices + column) * 4;
				job.vertices[texel] = weights[0] | (weights[1] << 8) | (weights[2] << 16) | (weights[3] << 24);
				job.vertices[texel + 1] = weights[4] | (weights[5] << 8) | (rgb565 << 16);
				job.vertices[texel + 2] = std::bit_cast<uint32_t>(land.heights[(qy * 16 + row) * 33 + qx * 16 + column]);
			}
		}

		const size_t quadTexel = (qy * 4 + qx * 2) * 4;
		job.quads[quadTexel] = slices[0] | (slices[1] << 8) | (slices[2] << 16) | (static_cast<uint32_t>(slices[3]) << 24);
		job.quads[quadTexel + 1] = slices[4] | (slices[5] << 8);
		job.quads[quadTexel + 4] = Key(request.x, request.y);
	}
	if (LandscapeSeamsFix::GetInstance().AddUnloadedCell(workerWorldSpace, request.x, request.y, borders)) {
		// Above the last two slices: ReadQuad's `pbr`.
		for (size_t quadTexel = 0; quadTexel < job.quads.size(); quadTexel += 8)
			job.quads[quadTexel + 1] |= 1u << 16;
	}
	return job;
}
