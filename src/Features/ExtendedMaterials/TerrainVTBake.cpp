#include "TerrainVTBake.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>

#include "Features/TerrainVariation.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

namespace
{
	/// ShaderCache::GetDefinesString's "NAME NAME=VALUE " list as name/value pairs.
	std::vector<std::pair<std::string, std::string>> ParseDefines(const std::string& text)
	{
		std::vector<std::pair<std::string, std::string>> defines;
		std::istringstream stream(text);
		std::string token;
		while (stream >> token) {
			const auto equals = token.find('=');
			if (equals == std::string::npos)
				defines.emplace_back(token, "");
			else
				defines.emplace_back(token.substr(0, equals), token.substr(equals + 1));
		}
		return defines;
	}

	void ReleaseShader(std::shared_future<ID3D11DeviceChild*>& future)
	{
		if (future.valid()) {
			if (auto* shader = future.get())
				shader->Release();
		}
		future = {};
	}

	void ReleaseShaders(std::unordered_map<uint32_t, std::shared_future<ID3D11DeviceChild*>>& shaders)
	{
		for (auto& [descriptor, future] : shaders)
			ReleaseShader(future);
		shaders.clear();
	}

	std::shared_future<ID3D11DeviceChild*> CompileLod(const char* profile, const char* entry)
	{
		return std::async(std::launch::async, [profile, entry]() {
			std::vector<std::pair<const char*, const char*>> defines;
			if (globals::features::terrainVariation.loaded)
				defines.emplace_back("TERRAIN_VARIATION", "");
			return Util::CompileShader(L"Data\\Shaders\\ExtendedMaterials\\TerrainVTLodBake.ps.hlsl", defines, profile, entry);
		}).share();
	}
}

void TerrainVTBake::SetupResources()
{
	auto* device = globals::d3d::device;
	try {
		D3D11_DEPTH_STENCIL_DESC depthDesc{};
		depthDesc.DepthEnable = FALSE;
		depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depthDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&depthDesc, depthState.put()));
		Util::SetResourceName(depthState.get(), "ExtendedMaterials::TerrainVTBake DepthStencilState");

		D3D11_RASTERIZER_DESC rasterDesc{};
		rasterDesc.FillMode = D3D11_FILL_SOLID;
		rasterDesc.CullMode = D3D11_CULL_NONE;
		rasterDesc.DepthClipEnable = FALSE;
		rasterDesc.ScissorEnable = TRUE;
		DX::ThrowIfFailed(device->CreateRasterizerState(&rasterDesc, rasterState.put()));
		Util::SetResourceName(rasterState.get(), "ExtendedMaterials::TerrainVTBake RasterizerState");

		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, lodSampler.put()));
		Util::SetResourceName(lodSampler.get(), "ExtendedMaterials::TerrainVTBake LodSampler");
	} catch (...) {
		logger::error("[Extended Materials] Terrain virtual texture bake state creation failed; pages do not bake");
		depthState = nullptr;
		rasterState = nullptr;
		lodSampler = nullptr;
		lodFailed = true;
		return;
	}
	lodVS = CompileLod("vs_5_0", "FullscreenVS");
	lodPS = CompileLod("ps_5_0", "TerrainVTLodBakePS");
}

void TerrainVTBake::ClearShaderCache()
{
	ReleaseShaders(vertexShaders);
	ReleaseShaders(pixelShaders);
	ReleaseShader(lodVS);
	ReleaseShader(lodPS);
	if (depthState) {
		lodFailed = false;
		lodVS = CompileLod("vs_5_0", "FullscreenVS");
		lodPS = CompileLod("ps_5_0", "TerrainVTLodBakePS");
	}
	loadedCells.clear();
}

bool TerrainVTBake::LodShadersReady()
{
	if (lodFailed || !lodVS.valid() || !lodPS.valid())
		return false;
	for (auto* future : { &lodVS, &lodPS }) {
		if (future->wait_for(std::chrono::seconds(0)) != std::future_status::ready)
			return false;
		if (!future->get()) {
			lodFailed = true;
			logger::error("[Extended Materials] Terrain virtual texture LOD bake shader failed to compile; pages do not bake");
			return false;
		}
	}
	return true;
}

ID3D11DeviceChild* TerrainVTBake::GetBakeShader(std::unordered_map<uint32_t, ShaderFuture>& shaders, uint32_t descriptor, const char* profile, const char* entry)
{
	auto it = shaders.find(descriptor);
	if (it == shaders.end()) {
		auto* shader = globals::state->currentShader;
		if (!shader)
			return nullptr;
		auto defines = ParseDefines(SIE::ShaderCache::GetDefinesString(*shader, descriptor));
		defines.emplace_back("EM_VT_BAKE", "");
		auto compile = [defines = std::move(defines), profile = std::string(profile), entry = std::string(entry)]() {
			std::vector<std::pair<const char*, const char*>> macros;
			macros.reserve(defines.size());
			for (const auto& [name, value] : defines)
				macros.emplace_back(name.c_str(), value.c_str());
			return Util::CompileShader(L"Data\\Shaders\\Lighting.hlsl", macros, profile.c_str(), entry.c_str());
		};
		it = shaders.emplace(descriptor, std::async(std::launch::async, std::move(compile)).share()).first;
	}
	if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		return nullptr;
	return it->second.get();
}

std::vector<std::pair<int32_t, int32_t>> TerrainVTBake::LoadedLandCells()
{
	std::vector<std::pair<int32_t, int32_t>> cells;
	const auto tes = globals::game::tes;
	if (tes && tes->gridCells) {
		const auto& gridCells = tes->gridCells;
		const int32_t length = static_cast<int32_t>(gridCells->length);
		const int32_t offsetX = tes->currentGridX - (length >> 1);
		const int32_t offsetY = tes->currentGridY - (length >> 1);
		for (int32_t y = 0; y < length; ++y) {
			for (int32_t x = 0; x < length; ++x) {
				RE::TESObjectCELL* cell = nullptr;
				if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
					// Skyrim 1.7 added a shared lock around the terrain-cell map lookup, as in UnifiedWater.
					static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
					const RE::BSReadLockGuard lock(*terrainCellMapLock);
					cell = gridCells->GetCell(x, y);
				} else {
					cell = gridCells->GetCell(x, y);
				}
				if (cell && cell->IsAttached() && cell->GetRuntimeData().cellLand)
					cells.emplace_back(x + offsetX, y + offsetY);
			}
		}
	}
	return cells;
}

void TerrainVTBake::TrackLoadedCells(TerrainVT& terrainVT, const std::vector<std::pair<int32_t, int32_t>>& a_cells)
{
	std::unordered_set<uint32_t> current;
	for (const auto& [x, y] : a_cells)
		current.insert(CellKey(x, y));
	const auto& cells = a_cells;

	const auto evict = [&](uint32_t key) {
		++terrainVT.counters.cellChanges;
		const int32_t x = static_cast<int16_t>(key & 0xFFFF);
		const int32_t y = static_cast<int16_t>(key >> 16);
		terrainVT.InvalidateWorldRect(static_cast<float>(x * kCellUnits), static_cast<float>(y * kCellUnits),
			static_cast<float>((x + 1) * kCellUnits), static_cast<float>((y + 1) * kCellUnits));
	};
	for (const auto& [x, y] : cells) {
		if (!loadedCells.contains(CellKey(x, y)))
			evict(CellKey(x, y));
	}
	for (const auto key : loadedCells) {
		if (!current.contains(key))
			evict(key);
	}
	loadedCells = std::move(current);
}

bool TerrainVTBake::PassesCoverPage(const TerrainVT::Page& page, const std::unordered_set<uint32_t>& drawnQuads) const
{
	// The border too: filter taps at the page edge read it, and the bake draws into it.
	const auto rect = page.RectWithBorder();
	for (const uint32_t cell : loadedCells) {
		const int32_t cx = static_cast<int16_t>(cell & 0xFFFF);
		const int32_t cy = static_cast<int16_t>(cell >> 16);
		for (int32_t q = 0; q < 4; ++q) {
			const int32_t qx = cx * 2 + (q & 1), qy = cy * 2 + (q >> 1);
			const double minX = qx * kQuadUnits, minY = qy * kQuadUnits;
			if (minX < rect.maxX && minX + kQuadUnits > rect.minX && minY < rect.maxY && minY + kQuadUnits > rect.minY && !drawnQuads.contains(CellKey(qx, qy)))
				return false;
		}
	}
	return true;
}

void TerrainVTBake::BeginBake()
{
	auto* context = globals::d3d::context;
	context->OMGetDepthStencilState(savedDepthState.put(), &savedStencilRef);
	context->VSGetConstantBuffers(LodTerrain::kConstantSlot, 1, savedVSConstants.put());
	context->PSGetConstantBuffers(LodTerrain::kConstantSlot, 1, savedPSConstants.put());
	ID3D11ShaderResourceView* views[2]{};
	context->PSGetShaderResources(LodTerrain::kDataSlot, 2, views);
	savedPSViews[0].attach(views[0]);
	savedPSViews[1].attach(views[1]);
	baking = true;
}

void TerrainVTBake::EndBake()
{
	auto* context = globals::d3d::context;
	baking = false;
	vt->EndBakes();
	context->OMSetDepthStencilState(savedDepthState.get(), savedStencilRef);
	ID3D11Buffer* vsConstants = savedVSConstants.get();
	context->VSSetConstantBuffers(LodTerrain::kConstantSlot, 1, &vsConstants);
	ID3D11Buffer* psConstants = savedPSConstants.get();
	context->PSSetConstantBuffers(LodTerrain::kConstantSlot, 1, &psConstants);
	ID3D11ShaderResourceView* views[2] = { savedPSViews[0].get(), savedPSViews[1].get() };
	context->PSSetShaderResources(LodTerrain::kDataSlot, 2, views);
	savedDepthState = nullptr;
	savedVSConstants = nullptr;
	savedPSConstants = nullptr;
	savedPSViews[0] = nullptr;
	savedPSViews[1] = nullptr;
	// The next terrain draw can reuse the last replayed technique without calling BeginTechnique.
	// Its hooks keep the vanilla shaders in the engine cache even when CS replacements are bound.
	auto* state = globals::state;
	auto* vs = state->customVertexShader ? state->customVertexShader : *globals::game::currentVertexShader;
	auto* ps = state->customPixelShader ? state->customPixelShader : *globals::game::currentPixelShader;
	context->VSSetShader(vs ? reinterpret_cast<ID3D11VertexShader*>(vs->shader) : nullptr, nullptr, 0);
	context->PSSetShader(ps ? reinterpret_cast<ID3D11PixelShader*>(ps->shader) : nullptr, nullptr, 0);
	// The engine binds its own input layout, topology and s0 only when they are dirty. The replayed draws
	// already cleared those flags, so state saved before the bake may be stale; mark it dirty instead.
	auto* flags = globals::game::stateUpdateFlags;
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_VIEWPORT);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_STENCILREF_MODE);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_RASTER_DEPTH_BIAS);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
	flags->set(RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	globals::game::shadowState->GetRuntimeData().PSSamplerModifiedBits |= 1;
	vt = nullptr;
	lod = nullptr;
}

void TerrainVTBake::DrawLodBackground(LodTerrain& lodTerrain, const TerrainVT::WorldRect& rect)
{
	auto* context = globals::d3d::context;
	const auto eye = Util::GetEyePosition();
	lodTerrain.BindForBake(context, float2(static_cast<float>(rect.minX), static_cast<float>(rect.minY)),
		float2(static_cast<float>(rect.minX - eye.x), static_cast<float>(rect.minY - eye.y)), static_cast<float>(rect.maxX - rect.minX));
	// The replayed terrain passes rebind only state the engine thinks changed: restore the input layout,
	// topology and s0 it bound, or they draw with no vertex input and the page keeps only this background.
	winrt::com_ptr<ID3D11InputLayout> layout;
	context->IAGetInputLayout(layout.put());
	D3D11_PRIMITIVE_TOPOLOGY topology;
	context->IAGetPrimitiveTopology(&topology);
	winrt::com_ptr<ID3D11SamplerState> engineSampler;
	context->PSGetSamplers(0, 1, engineSampler.put());
	ID3D11SamplerState* sampler = lodSampler.get();
	context->PSSetSamplers(0, 1, &sampler);
	context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
	context->OMSetDepthStencilState(depthState.get(), 0);
	context->RSSetState(rasterState.get());
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(static_cast<ID3D11VertexShader*>(lodVS.get()), nullptr, 0);
	context->PSSetShader(static_cast<ID3D11PixelShader*>(lodPS.get()), nullptr, 0);
	context->Draw(3, 0);
	context->IASetInputLayout(layout.get());
	context->IASetPrimitiveTopology(topology);
	sampler = engineSampler.get();
	context->PSSetSamplers(0, 1, &sampler);
}

void TerrainVTBake::Bake(TerrainVT& terrainVT, LodTerrain& lodTerrain, const std::vector<TerrainPass>& passes,
	uint64_t contentKey, const std::function<void(size_t index)>& draw)
{
	if (!terrainVT.Enabled() || !depthState || lodTerrain.Failed())
		return;

	TrackLoadedCells(terrainVT, LoadedLandCells());
	if (contentKey != bakedContentKey) {
		bakedContentKey = contentKey;
		terrainVT.InvalidateAll();
	}
	if (!LodShadersReady())
		return;

	// The quads drawn this frame, by the quad their bound's centre lies in.
	std::unordered_set<uint32_t> drawnQuads;
	for (const auto& pass : passes)
		drawnQuads.insert(CellKey(static_cast<int32_t>(std::floor((static_cast<double>(pass.minX) + pass.maxX) * 0.5 / kQuadUnits)),
			static_cast<int32_t>(std::floor((static_cast<double>(pass.minY) + pass.maxY) * 0.5 / kQuadUnits))));

	// A page already showing gains nothing from a bake that still misses the same land.
	const auto pages = terrainVT.TakeBakes(float2(Util::GetEyePosition().x, Util::GetEyePosition().y), [&](const TerrainVT::Page& page) {
		return PassesCoverPage(page, drawnQuads) || (page.mip > kStrictMips && !terrainVT.Published(page));
	});
	if (pages.empty())
		return;

	vt = &terrainVT;
	lod = &lodTerrain;
	BeginBake();
	// EndBake restores the engine's state even when a draw throws (a failed constant buffer Map); the page that
	// threw is not finished, so it stays unpublished and bakes again later.
	try {
		for (const auto& page : pages) {
			const bool covered = PassesCoverPage(page, drawnQuads);

			currentPage = page;
			const auto rect = terrainVT.BeginPage(page);
			DrawLodBackground(lodTerrain, rect);

			bakeIncomplete = false;
			for (size_t i = 0; i < passes.size() && !bakeIncomplete; ++i) {
				const auto& pass = passes[i];
				if (pass.minX < rect.maxX && pass.maxX > rect.minX && pass.minY < rect.maxY && pass.maxY > rect.minY)
					draw(i);
			}
			if (!bakeIncomplete)
				terrainVT.FinishPage(page, covered);
		}
	} catch (const std::exception& e) {
		logger::error("[Extended Materials] Terrain virtual texture page bake failed: {}", e.what());
	}
	EndBake();
}

std::vector<TerrainVT::Page> TerrainVTBake::TakeGraphPages(TerrainVT& terrainVT, float2 eye, const std::vector<std::pair<int32_t, int32_t>>& landCells,
	uint64_t contentKey)
{
	if (!terrainVT.Enabled())
		return {};
	TrackLoadedCells(terrainVT, landCells);
	if (contentKey != bakedContentKey) {
		bakedContentKey = contentKey;
		terrainVT.InvalidateAll();
	}
	return terrainVT.TakeBakes(eye, [&](const TerrainVT::Page& page) { return GraphBakeOf(terrainVT, page, true) != GraphBake::Wait; });
}

void TerrainVTBake::SetGraphQuads(TerrainVT& terrainVT, const std::vector<GraphQuad>& a_quads)
{
	std::unordered_map<uint32_t, uint64_t> current;
	for (const auto& quad : a_quads) {
		const auto x = static_cast<int32_t>(std::floor(quad.x / kQuadUnits));
		const auto y = static_cast<int32_t>(std::floor(quad.y / kQuadUnits));
		current[CellKey(x, y)] += quad.version;
	}
	const auto stale = [&](uint32_t a_key) {
		const float x = static_cast<int16_t>(a_key & 0xFFFF), y = static_cast<int16_t>(a_key >> 16);
		constexpr auto kSide = static_cast<float>(kQuadUnits);
		terrainVT.InvalidateWorldRect(x * kSide, y * kSide, (x + 1) * kSide, (y + 1) * kSide);
	};
	for (const auto& [key, version] : current)
		if (const auto last = graphQuads.find(key); last == graphQuads.end() || last->second != version)
			stale(key);
	for (const auto& [key, version] : graphQuads)
		if (!current.contains(key))
			stale(key);
	graphQuadKeys.clear();
	for (const auto& [key, version] : current)
		graphQuadKeys.insert(key);
	graphQuads = std::move(current);
}

bool TerrainVTBake::GraphQuadsUnder(const TerrainVT::Page& page) const
{
	const auto rect = page.RectWithBorder();
	for (auto y = static_cast<int32_t>(std::floor(rect.minY / kQuadUnits)); y * kQuadUnits < rect.maxY; ++y)
		for (auto x = static_cast<int32_t>(std::floor(rect.minX / kQuadUnits)); x * kQuadUnits < rect.maxX; ++x)
			if (graphQuadKeys.contains(CellKey(x, y)))
				return true;
	return false;
}

TerrainVTBake::GraphBake TerrainVTBake::GraphBakeOf(TerrainVT& terrainVT, const TerrainVT::Page& page, bool a_landDrawn) const
{
	static const std::unordered_set<uint32_t> kNone;
	if (PassesCoverPage(page, a_landDrawn ? graphQuadKeys : kNone))
		return GraphBake::Complete;
	return page.mip > kStrictMips && !terrainVT.Published(page) ? GraphBake::Incomplete : GraphBake::Wait;
}

void TerrainVTBake::ShaderHacks()
{
	auto* context = globals::d3d::context;
	auto* state = globals::state;
	auto* vertexShader = GetBakeShader(vertexShaders, state->currentVertexDescriptor, "vs_5_0", "main");
	auto* pixelShader = GetBakeShader(pixelShaders, state->currentPixelDescriptor, "ps_5_0", "TerrainVTBakePS");

	// The draw still runs: with no target and no pixel shader it writes nothing.
	if (!vertexShader || !pixelShader) {
		bakeIncomplete = true;
		context->OMSetRenderTargets(0, nullptr, nullptr);
		context->PSSetShader(nullptr, nullptr, 0);
		return;
	}

	vt->BeginPage(currentPage);
	context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
	context->OMSetDepthStencilState(depthState.get(), 0);
	context->RSSetState(rasterState.get());
	// The tile the vertex shader draws into (VTBakeRect).
	lod->Bind(context);
	context->VSSetShader(static_cast<ID3D11VertexShader*>(vertexShader), nullptr, 0);
	context->PSSetShader(static_cast<ID3D11PixelShader*>(pixelShader), nullptr, 0);
}
