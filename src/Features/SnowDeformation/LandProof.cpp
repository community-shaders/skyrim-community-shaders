#include "Features/SnowDeformation.h"

#include <filesystem>
#include <fstream>
#include <future>
#include <unordered_map>
#include <unordered_set>

#include "Features/SnowDeformation/PluginLand.h"
#include "Globals.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/Format.h"

namespace
{
	constexpr float kCellSize = 4096.0f;
	constexpr float kTexelSize = kCellSize / float(SnowPluginLand::kCellTexels);
	// One empty texel around the map, so a filtered read at its edge blends towards no snow.
	constexpr uint32_t kBorder = 1;
	// Cell coordinates past this are not a worldspace's land.
	constexpr int32_t kMaxCell = 255;

	/// Where a plugin's own forms land at runtime: form ID = base | (file-local ID & mask).
	struct FormSpace
	{
		uint32_t base = 0;
		uint32_t mask = 0;
	};

	/// What a read needs from the game, taken on the render thread.
	struct ProofRequest
	{
		uint32_t world = 0;
		uint64_t snowKey = 0;
		bool defaultIsSnow = false;
		std::unordered_set<uint32_t> snowTextures;
		// Active plugins in load order, lower-case names.
		std::vector<std::string> plugins;
		std::unordered_map<std::string, FormSpace> formSpaces;
	};

	/// The share of snow land textures over a worldspace, rows running south to north.
	struct ProofMap
	{
		uint32_t world = 0;
		uint64_t snowKey = 0;
		int32_t minCellX = 0;
		int32_t minCellY = 0;
		uint32_t width = 0;
		uint32_t height = 0;
		std::vector<uint8_t> texels;
		uint32_t pluginsWithLand = 0;
		uint32_t cells = 0;
		double seconds = 0.0;
	};

	struct ProofState
	{
		std::future<ProofMap> pending;
		std::unique_ptr<Texture2D> texture;
		// The worldspace and snow textures of the last finished read, with or without land in it.
		uint32_t world = 0;
		uint64_t snowKey = 0;
		float4 frame{};
		// What the read in flight was asked for.
		uint32_t pendingWorld = 0;
		uint64_t pendingSnowKey = 0;
		// The inputs the snow key was last worked out for.
		uint32_t checkedWorld = 0;
		uint32_t checkedDepthVersion = 0;
	};

	ProofState proof;

	uint64_t CellKey(int32_t a_x, int32_t a_y)
	{
		return (uint64_t(uint32_t(a_x)) << 32) | uint32_t(a_y);
	}

	/// Appends one plugin's land for the request's worldspace.
	void ReadPluginLand(const std::string& a_name, const ProofRequest& a_request, std::vector<SnowPluginLand::CellSnow>& a_cells)
	{
		std::ifstream file(std::filesystem::path("Data") / a_name, std::ios::binary);
		if (!file)
			return;
		const SnowPluginLand::ReadAt read = [&](uint64_t a_offset, std::span<uint8_t> a_out) {
			file.clear();
			file.seekg(std::streamoff(a_offset));
			file.read(reinterpret_cast<char*>(a_out.data()), std::streamsize(a_out.size()));
			return size_t(file.gcount()) == a_out.size();
		};

		auto masters = SnowPluginLand::ReadMasters(read);
		for (auto& master : masters)
			master = Util::ToLower(master);
		// The top byte of a file-local form ID picks a master, or the plugin itself past the last one.
		const auto resolve = [&](uint32_t a_local) -> uint32_t {
			const uint32_t owner = a_local >> 24;
			const auto space = a_request.formSpaces.find(owner < masters.size() ? masters[owner] : a_name);
			return space == a_request.formSpaces.end() ? 0 : space->second.base | (a_local & space->second.mask);
		};

		SnowPluginLand::ReadWorldLand(
			read,
			[&](uint32_t a_local) { return resolve(a_local) == a_request.world; },
			[&](uint32_t a_local) { return a_local == 0 ? a_request.defaultIsSnow : a_request.snowTextures.contains(resolve(a_local)); },
			a_cells);
	}

	/// Reads every active plugin's land for the worldspace; a later plugin's cell replaces an earlier one's.
	ProofMap ReadProof(ProofRequest a_request)
	{
		const auto start = std::chrono::steady_clock::now();
		ProofMap map;
		map.world = a_request.world;
		map.snowKey = a_request.snowKey;

		std::vector<SnowPluginLand::CellSnow> cells;
		std::unordered_map<uint64_t, size_t> latest;
		for (const auto& name : a_request.plugins) {
			const size_t first = cells.size();
			try {
				ReadPluginLand(name, a_request, cells);
			} catch (const std::exception& e) {
				// A plugin that cannot be read leaves the land of the plugins before it in place.
				cells.resize(first);
				logger::warn("[SNOW DEFORMATION] Far land snow map: skipped {} ({})", name, e.what());
			}
			if (cells.size() == first)
				continue;
			++map.pluginsWithLand;
			for (size_t i = first; i < cells.size(); ++i)
				if (std::abs(cells[i].x) <= kMaxCell && std::abs(cells[i].y) <= kMaxCell)
					latest[CellKey(cells[i].x, cells[i].y)] = i;
		}

		if (!latest.empty()) {
			int32_t maxCellX = INT32_MIN;
			int32_t maxCellY = INT32_MIN;
			map.minCellX = INT32_MAX;
			map.minCellY = INT32_MAX;
			for (const auto& [key, index] : latest) {
				map.minCellX = std::min(map.minCellX, cells[index].x);
				map.minCellY = std::min(map.minCellY, cells[index].y);
				maxCellX = std::max(maxCellX, cells[index].x);
				maxCellY = std::max(maxCellY, cells[index].y);
			}
			const uint32_t side = SnowPluginLand::kCellTexels;
			map.width = uint32_t(maxCellX - map.minCellX + 1) * side + 2 * kBorder;
			map.height = uint32_t(maxCellY - map.minCellY + 1) * side + 2 * kBorder;
			map.texels.assign(size_t(map.width) * map.height, 0);
			for (const auto& [key, index] : latest) {
				const auto& cell = cells[index];
				const size_t column = size_t(cell.x - map.minCellX) * side + kBorder;
				const size_t row = size_t(cell.y - map.minCellY) * side + kBorder;
				for (uint32_t texelY = 0; texelY < side; ++texelY)
					std::memcpy(&map.texels[(row + texelY) * map.width + column], &cell.snow[size_t(texelY) * side], side);
			}
			map.cells = uint32_t(latest.size());
		}
		map.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		return map;
	}

	uint64_t MixKey(uint64_t a_value)
	{
		a_value += 0x9E3779B97F4A7C15ull;
		a_value = (a_value ^ (a_value >> 30)) * 0xBF58476D1CE4E5B9ull;
		a_value = (a_value ^ (a_value >> 27)) * 0x94D049BB133111EBull;
		return a_value ^ (a_value >> 31);
	}
}

float4 SnowDeformation::RefreshLodLandProof()
{
	if (proof.pending.valid() && proof.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
		ProofMap map;
		try {
			map = proof.pending.get();
		} catch (const std::exception& e) {
			// A failed read counts as a finished one without land, so it is not started again every frame.
			map = {};
			map.world = proof.pendingWorld;
			map.snowKey = proof.pendingSnowKey;
			logger::warn("[SNOW DEFORMATION] Far land snow map: read failed ({})", e.what());
		}
		proof.world = map.world;
		proof.snowKey = map.snowKey;
		proof.frame = {};
		proof.texture.reset();
		if (!map.texels.empty()) {
			proof.texture.reset(SD_MakeTexture2D(map.width, map.height, DXGI_FORMAT_R8_UNORM, "SnowDeformation::LodLandProof", D3D11_BIND_SHADER_RESOURCE));
			globals::d3d::context->UpdateSubresource(proof.texture->resource.get(), 0, nullptr, map.texels.data(), map.width, 0);
			proof.frame = {
				float(map.minCellX) * kCellSize - float(kBorder) * kTexelSize,
				float(map.minCellY) * kCellSize - float(kBorder) * kTexelSize,
				1.0f / (float(map.width) * kTexelSize),
				1.0f / (float(map.height) * kTexelSize)
			};
		}
		BindLodLandProof(globals::d3d::context);
		logger::info("[SNOW DEFORMATION] Far land snow map for worldspace {:08X}: {} cells from {} plugins, {} x {} texels, {:.2f} s",
			map.world, map.cells, map.pluginsWithLand, map.width, map.height, map.seconds);
	}

	RE::TESWorldSpace* world = nullptr;
	if (auto* tes = globals::game::tes)
		world = tes->GetRuntimeData2().worldSpace;
	// The LOD land a child worldspace draws is its parent's.
	while (world && world->parentWorld && world->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLODData))
		world = world->parentWorld;
	if (!world || !settings.EnableSnowDeformation)
		return {};

	const uint32_t depthVersion = snowDepthVersion.load(std::memory_order_acquire);
	if (!proof.pending.valid() && (world->formID != proof.checkedWorld || depthVersion != proof.checkedDepthVersion)) {
		proof.checkedWorld = world->formID;
		proof.checkedDepthVersion = depthVersion;

		ProofRequest request;
		request.world = world->formID;
		request.defaultIsSnow = LandTextureCarriesSnow(GetDefaultLandTexture());
		request.snowKey = MixKey(request.defaultIsSnow ? 1 : 2);
		auto* dataHandler = RE::TESDataHandler::GetSingleton();
		for (auto* landTexture : dataHandler->GetFormArray<RE::TESLandTexture>()) {
			if (landTexture && LandTextureCarriesSnow(landTexture)) {
				request.snowTextures.insert(landTexture->formID);
				request.snowKey ^= MixKey(landTexture->formID);
			}
		}

		if (request.world != proof.world || request.snowKey != proof.snowKey) {
			for (auto* file : dataHandler->files) {
				if (!file || file->GetCompileIndex() == 0xFF)
					continue;
				const std::string name = Util::ToLower(std::string(file->GetFilename()));
				request.plugins.push_back(name);
				request.formSpaces[name] = file->IsLight() ?
				                               FormSpace{ 0xFE000000u | uint32_t(file->GetSmallFileCompileIndex()) << 12, 0xFFFu } :
				                               FormSpace{ uint32_t(file->GetCompileIndex()) << 24, 0xFFFFFFu };
			}
			proof.pendingWorld = request.world;
			proof.pendingSnowKey = request.snowKey;
			proof.pending = std::async(std::launch::async, ReadProof, std::move(request));
		}
	}

	return world->formID == proof.world ? proof.frame : float4{};
}

void SnowDeformation::BindLodLandProof(ID3D11DeviceContext* a_context)
{
	ID3D11ShaderResourceView* srv = proof.texture ? proof.texture->srv.get() : nullptr;
	a_context->PSSetShaderResources(kLodLandProofSlot, 1, &srv);
}
