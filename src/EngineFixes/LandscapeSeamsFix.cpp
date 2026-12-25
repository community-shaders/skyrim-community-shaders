#include "LandscapeSeamsFix.h"

#include "Features/TerrainHelper.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

namespace
{
	constexpr uint32_t SeamsFlag = static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::LandscapeSeams);

	constexpr uint32_t FlagPbr = 1u << 0;
	constexpr uint32_t FlagGlint = 1u << 8;
	constexpr uint32_t FlagDisplacement = 1u << 16;
	constexpr uint32_t FlagValid = 1u << 31;

	constexpr int GridMax = static_cast<int>(LandscapeSeamsFix::GridSize) - 1;
	constexpr float QuadSize = 2048.0f;
	/// The height blend cubes weights, so a border difference of a few steps already shows as a line.
	constexpr float MinDelta = 2.0f / 255.0f;
	constexpr float MinLayerWeight = 4.0f / 255.0f;
	constexpr size_t MaxFieldTextures = 56;

	constexpr auto DiffuseTexture = static_cast<RE::BSTextureSet::Texture>(0);
	constexpr auto NormalTexture = static_cast<RE::BSTextureSet::Texture>(1);
	constexpr auto DisplacementTexture = static_cast<RE::BSTextureSet::Texture>(3);
	constexpr auto RmaosTexture = static_cast<RE::BSTextureSet::Texture>(5);

	constexpr int PerimeterIndex(int a_x, int a_y)
	{
		return static_cast<int>(LandscapeSeamsFix::PerimeterIndex(static_cast<uint32_t>(a_x), static_cast<uint32_t>(a_y)));
	}

	constexpr int VertexIndex(int a_x, int a_y)
	{
		return a_y * static_cast<int>(LandscapeSeamsFix::GridSize) + a_x;
	}

	RE::BSGeometry* GetQuadGeometry(RE::TESObjectLAND* a_land, uint32_t a_quad)
	{
		auto* node = a_land->loadedData->mesh[a_quad];
		if (node == nullptr)
			return nullptr;
		const auto& children = node->GetChildren();
		return children.empty() ? nullptr : static_cast<RE::BSGeometry*>(children[0].get());
	}

	void ReadQuad(RE::TESObjectLAND* a_land, uint32_t a_quad, LandscapeSeamsFix::Quad& a_out)
	{
		const auto& data = *a_land->loadedData;

		auto* base = data.defQuadTextures[a_quad];
		a_out.slots[0] = base != nullptr ? base : GetDefaultLandTexture();
		for (uint32_t layer = 0; layer + 1 < LandscapeSeamsFix::EngineLayers; ++layer) {
			a_out.slots[layer + 1] = data.quadTextures[a_quad][layer];
		}

		a_out.grid = std::make_unique<LandscapeSeamsFix::WeightGrid>();
		auto& grid = *a_out.grid;
		for (uint32_t vertex = 0; vertex < LandscapeSeamsFix::GridVertices; ++vertex) {
			int total = 0;
			for (uint32_t layer = 0; layer < LandscapeSeamsFix::EngineLayers; ++layer) {
				total += static_cast<uint8_t>(data.percents[a_quad][vertex][layer]);
			}
			grid[0][vertex] = static_cast<uint8_t>(std::clamp(255 - total, 0, 255));
			for (uint32_t layer = 0; layer + 1 < LandscapeSeamsFix::EngineLayers; ++layer) {
				grid[layer + 1][vertex] = a_out.slots[layer + 1] != nullptr ? static_cast<uint8_t>(data.percents[a_quad][vertex][layer]) : uint8_t{ 0 };
			}
		}

		for (int y = 0; y <= GridMax; ++y) {
			for (int x = 0; x <= GridMax; ++x) {
				if (x != 0 && x != GridMax && y != 0 && y != GridMax)
					continue;
				for (uint32_t layer = 0; layer < LandscapeSeamsFix::EngineLayers; ++layer) {
					a_out.border[layer][PerimeterIndex(x, y)] = grid[layer][VertexIndex(x, y)];
				}
			}
		}
	}

	/** @brief Calls a_function(x, y) for each border vertex of a quad. */
	template <class Function>
	void ForEachBorderVertex(Function&& a_function)
	{
		for (int y = 0; y <= GridMax; ++y) {
			for (int x = 0; x <= GridMax; x += (y == 0 || y == GridMax) ? 1 : GridMax)
				a_function(x, y);
		}
	}

	/** @brief Sum of a quad's layer weights at a border vertex. */
	float BorderTotal(const LandscapeSeamsFix::Quad& a_quad, uint32_t a_perimeter)
	{
		float total = 0.0f;
		for (uint32_t slot = 0; slot < LandscapeSeamsFix::EngineLayers; ++slot) {
			if (a_quad.slots[slot] != nullptr)
				total += a_quad.border[slot][a_perimeter];
		}
		return total;
	}

	/** @brief True when the quad draws the texture, as one of its own layers or a borrowed one. */
	bool Holds(const LandscapeSeamsFix::Quad& a_quad, const RE::TESLandTexture* a_texture)
	{
		return std::ranges::contains(a_quad.slots, a_texture) || std::ranges::contains(a_quad.extras, a_texture);
	}

	struct FieldTexture
	{
		RE::TESLandTexture* texture = nullptr;
		int slot = -1;
		std::array<float, LandscapeSeamsFix::PerimeterVertices> delta{};
	};

	/** @brief Identifies a quad's blend, 0 for none. */
	size_t HashBlend(const LandscapeSeamsFix::Healed& a_healed)
	{
		if (!a_healed.active)
			return 0;
		const auto bytes = [](const auto& a_array) {
			return std::hash<std::string_view>{}({ reinterpret_cast<const char*>(a_array.data()), sizeof(a_array) });
		};
		return (bytes(a_healed.weights) * 31 + bytes(a_healed.extras)) | 1;
	}

	struct FieldTextures
	{
		std::array<FieldTexture, MaxFieldTextures> entries;
		size_t count = 0;

		int FindOrAdd(RE::TESLandTexture* a_texture)
		{
			for (size_t i = 0; i < count; ++i) {
				if (entries[i].texture == a_texture)
					return static_cast<int>(i);
			}
			if (count == MaxFieldTextures)
				return -1;
			entries[count].texture = a_texture;
			return static_cast<int>(count++);
		}
	};
}

bool LandscapeSeamsFix::IsBlended(RE::BSGeometry* a_geometry)
{
	const std::shared_lock lock(mutex);
	const auto loadedIt = loadedQuads.find(a_geometry);
	if (loadedIt == loadedQuads.end())
		return false;
	const auto quadIt = quads.find(loadedIt->second);
	return quadIt != quads.end() && quadIt->second.resources;
}

void LandscapeSeamsFix::Bind(RE::BSGeometry* a_geometry)
{
	std::shared_ptr<Resources> resources;
	{
		const std::shared_lock lock(mutex);
		if (const auto loadedIt = loadedQuads.find(a_geometry); loadedIt != loadedQuads.end()) {
			if (const auto quadIt = quads.find(loadedIt->second); quadIt != quads.end())
				resources = quadIt->second.resources;
		}
	}

	std::array<ID3D11ShaderResourceView*, NumPSTextures> views{};
	if (resources) {
		views[0] = resources->weights.get();
		views[1] = resources->data.get();
		for (uint32_t extra = 0; extra < MaxExtraLayers; ++extra) {
			for (uint32_t texture = 0; texture < TexturesPerExtra; ++texture) {
				const auto& source = resources->extras[extra][texture];
				if (source != nullptr && source->rendererTexture != nullptr)
					views[2 + extra * TexturesPerExtra + texture] = REX::W32::AsReal(source->rendererTexture->resourceView);
			}
		}
	}

	globals::d3d::context->PSSetShaderResources(FirstPSTexture, NumPSTextures, views.data());

	for (uint32_t extra = 0; extra < MaxExtraLayers; ++extra) {
		const auto* source = resources ? resources->displacements[extra].get() : nullptr;
		boundDisplacements[extra] = source != nullptr && source->rendererTexture != nullptr ? REX::W32::AsReal(source->rendererTexture->resourceView) : nullptr;
	}
	boundResources = std::move(resources);
}

uint32_t LandscapeSeamsFix::FindSharers(const QuadKey& a_key, int a_x, int a_y, std::array<Sharer, 3>& a_out) const
{
	uint32_t count = 0;
	const int sideX = a_x == 0 ? -1 : (a_x == GridMax ? 1 : 0);
	const int sideY = a_y == 0 ? -1 : (a_y == GridMax ? 1 : 0);
	// The diagonal neighbour meets the quad only at a corner.
	const bool corner = sideX != 0 && sideY != 0;
	for (const auto [dx, dy] : { std::pair{ sideX, 0 }, std::pair{ 0, sideY }, corner ? std::pair{ sideX, sideY } : std::pair{ 0, 0 } }) {
		if (dx == 0 && dy == 0)
			continue;
		const auto it = quads.find(QuadKey{ a_key.worldSpace, a_key.x + dx, a_key.y + dy });
		if (it == quads.end())
			continue;
		const uint32_t perimeter = PerimeterIndex(dx == 0 ? a_x : GridMax - a_x, dy == 0 ? a_y : GridMax - a_y);
		if (BorderTotal(it->second, perimeter) > 0.0f)
			a_out[count++] = { &it->second, perimeter };
	}
	return count;
}

void LandscapeSeamsFix::SelectExtras(const QuadKey& a_key, Quad& a_quad) const
{
	struct Candidate
	{
		RE::TESLandTexture* texture;
		float sum = 0.0f;
		float max = 0.0f;
	};
	std::vector<Candidate> candidates;

	ForEachBorderVertex([&](int x, int y) {
		std::array<Sharer, 3> sharers;
		const uint32_t count = FindSharers(a_key, x, y, sharers);
		for (uint32_t i = 0; i < count; ++i) {
			const auto& [quad, perimeter] = sharers[i];
			const float scale = 1.0f / (BorderTotal(*quad, perimeter) * static_cast<float>(count + 1));
			for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
				auto* texture = quad->slots[slot];
				if (texture == nullptr || quad->border[slot][perimeter] == 0 || std::ranges::contains(a_quad.slots, texture))
					continue;
				auto it = std::ranges::find(candidates, texture, &Candidate::texture);
				if (it == candidates.end())
					it = candidates.insert(candidates.end(), Candidate{ texture });
				const float weight = quad->border[slot][perimeter] * scale;
				it->sum += weight;
				it->max = std::max(it->max, weight);
			}
		}
	});

	std::erase_if(candidates, [&](const Candidate& a_candidate) {
		if (a_candidate.max < MinLayerWeight || a_candidate.texture->textureSet == nullptr)
			return true;
		// The vanilla terrain shader would read a PBR base color as an sRGB diffuse.
		return !a_quad.pbr && globals::features::truePBR.IsPBRTextureSet(Util::ResolveSeasonalSwap(a_candidate.texture->textureSet));
	});
	std::ranges::sort(candidates, [](const Candidate& a_left, const Candidate& a_right) {
		return a_left.sum != a_right.sum ? a_left.sum > a_right.sum : a_left.texture->GetFormID() < a_right.texture->GetFormID();
	});

	a_quad.extras.fill(nullptr);
	for (size_t i = 0; i < std::min<size_t>(candidates.size(), MaxExtraLayers); ++i)
		a_quad.extras[i] = candidates[i].texture;
	a_quad.extrasValid = true;
}

std::vector<LandscapeSeamsFix::QuadKey> LandscapeSeamsFix::CollectRebuilds(const std::vector<QuadKey>& a_changed)
{
	const auto addAround = [](const auto& a_keys, std::unordered_set<QuadKey, QuadKeyHash>& a_out) {
		for (const auto& key : a_keys) {
			for (int dy = -1; dy <= 1; ++dy) {
				for (int dx = -1; dx <= 1; ++dx)
					a_out.insert({ key.worldSpace, key.x + dx, key.y + dy });
			}
		}
	};

	// Border weights change the neighbours' choice of borrowed textures.
	std::unordered_set<QuadKey, QuadKeyHash> reselected;
	addAround(a_changed, reselected);
	for (const auto& key : reselected) {
		if (const auto it = quads.find(key); it != quads.end())
			it->second.extrasValid = false;
	}

	// And that choice changes what their own neighbours may keep on the shared border.
	std::unordered_set<QuadKey, QuadKeyHash> affected;
	addAround(reselected, affected);
	std::vector<QuadKey> rebuilds;
	for (const auto& key : affected) {
		const auto it = quads.find(key);
		if (it != quads.end() && it->second.grid && it->second.geometry)
			rebuilds.push_back(key);
	}

	std::unordered_set<QuadKey, QuadKeyHash> read;
	addAround(rebuilds, read);
	for (const auto& key : read) {
		if (const auto it = quads.find(key); it != quads.end() && !it->second.extrasValid)
			SelectExtras(key, it->second);
	}
	return rebuilds;
}

void LandscapeSeamsFix::Heal(const QuadKey& a_key, const Quad& a_quad, Healed& a_out) const
{
	a_out.active = false;
	a_out.extras = a_quad.extras;
	a_out.extraCount = static_cast<uint32_t>(std::ranges::count_if(a_quad.extras, [](const auto* a_texture) { return a_texture != nullptr; }));

	const auto& grid = *a_quad.grid;

	FieldTextures textures;
	std::array<int, EngineLayers> slotTexture{};
	// A texture in two slots is merged into the first: the height blend would weigh its halves apart from a whole.
	bool repeated = false;
	for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
		slotTexture[slot] = -1;
		if (a_quad.slots[slot] == nullptr)
			continue;
		const int index = textures.FindOrAdd(a_quad.slots[slot]);
		slotTexture[slot] = index;
		if (index >= 0) {
			if (textures.entries[index].slot < 0)
				textures.entries[index].slot = static_cast<int>(slot);
			else
				repeated = true;
		}
	}

	float maxDelta = 0.0f;
	ForEachBorderVertex([&](int x, int y) {
		const int perimeter = PerimeterIndex(x, y);
		const int vertex = VertexIndex(x, y);

		std::array<float, MaxFieldTextures> own{};
		float ownTotal = 0.0f;
		for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
			if (slotTexture[slot] >= 0)
				ownTotal += grid[slot][vertex];
		}
		if (ownTotal <= 0.0f)
			return;
		for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
			if (slotTexture[slot] >= 0)
				own[slotTexture[slot]] += grid[slot][vertex] / ownTotal;
		}

		std::array<Sharer, 3> sharers;
		const uint32_t count = FindSharers(a_key, x, y, sharers);
		if (count == 0)
			return;

		// Every quad at the vertex sums the same weights, so all of them reach the same blend. A texture one of
		// them cannot draw fades out on all of them: kept on one side only, it would end in a line there.
		std::array<float, MaxFieldTextures> target = own;
		for (uint32_t i = 0; i < count; ++i) {
			const auto& [quad, neighbourPerimeter] = sharers[i];
			const float total = BorderTotal(*quad, neighbourPerimeter);
			for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
				const auto weight = quad->border[slot][neighbourPerimeter];
				if (quad->slots[slot] == nullptr || weight == 0 || !Holds(a_quad, quad->slots[slot]))
					continue;
				if (const int index = textures.FindOrAdd(quad->slots[slot]); index >= 0)
					target[index] += weight / total;
			}
		}
		float kept = 0.0f;
		for (size_t i = 0; i < textures.count; ++i) {
			for (uint32_t n = 0; n < count && target[i] > 0.0f; ++n) {
				if (!Holds(*sharers[n].quad, textures.entries[i].texture))
					target[i] = 0.0f;
			}
			kept += target[i];
		}
		// Nothing in common to meet at.
		if (kept <= 0.0f)
			return;

		for (size_t i = 0; i < textures.count; ++i) {
			const float delta = target[i] / kept - own[i];
			textures.entries[i].delta[perimeter] = delta;
			maxDelta = std::max(maxDelta, std::abs(delta));
		}
	});

	if (maxDelta < MinDelta && !repeated)
		return;

	std::array<float, GridSize> falloff{};
	for (int distance = 0; distance <= GridMax; ++distance) {
		const float t = std::min(1.0f, static_cast<float>(distance) / static_cast<float>(BlendRadius));
		falloff[distance] = 1.0f - t * t * (3.0f - 2.0f * t);
	}

	std::vector<std::array<float, GridVertices>> fields(textures.count);

	for (size_t i = 0; i < textures.count; ++i) {
		const auto& delta = textures.entries[i].delta;
		const float corner00 = delta[PerimeterIndex(0, 0)];
		const float corner10 = delta[PerimeterIndex(GridMax, 0)];
		const float corner01 = delta[PerimeterIndex(0, GridMax)];
		const float corner11 = delta[PerimeterIndex(GridMax, GridMax)];

		auto& field = fields[i];
		for (int y = 0; y <= GridMax; ++y) {
			const float fy0 = falloff[y];
			const float fy1 = falloff[GridMax - y];
			const float west = delta[PerimeterIndex(0, y)];
			const float east = delta[PerimeterIndex(GridMax, y)];
			for (int x = 0; x <= GridMax; ++x) {
				const float fx0 = falloff[x];
				const float fx1 = falloff[GridMax - x];
				const int vertex = VertexIndex(x, y);

				float raw = 0.0f;
				float rawTotal = 0.0f;
				for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
					if (slotTexture[slot] < 0)
						continue;
					rawTotal += grid[slot][vertex];
					if (slotTexture[slot] == static_cast<int>(i))
						raw += grid[slot][vertex];
				}
				raw = rawTotal > 0.0f ? raw / rawTotal : 0.0f;

				float value = fx0 * west + fx1 * east + fy0 * delta[PerimeterIndex(x, 0)] + fy1 * delta[PerimeterIndex(x, GridMax)];
				value -= fx0 * fy0 * corner00 + fx1 * fy0 * corner10 + fx0 * fy1 * corner01 + fx1 * fy1 * corner11;
				value = std::max(0.0f, raw + value);

				field[vertex] = value;
			}
		}
	}

	std::array<int, MaxFieldTextures> layerOf{};
	layerOf.fill(-1);

	for (size_t i = 0; i < textures.count; ++i) {
		const auto& entry = textures.entries[i];
		if (entry.slot >= 0) {
			layerOf[i] = entry.slot;
		} else if (const auto extra = std::ranges::find(a_quad.extras, entry.texture); extra != a_quad.extras.end()) {
			layerOf[i] = static_cast<int>(EngineLayers + (extra - a_quad.extras.begin()));
		}
	}

	for (auto& layer : a_out.weights) {
		layer.fill(0);
	}

	for (uint32_t vertex = 0; vertex < GridVertices; ++vertex) {
		float total = 0.0f;
		for (size_t i = 0; i < textures.count; ++i) {
			if (layerOf[i] >= 0)
				total += fields[i][vertex];
		}
		if (total <= 0.0f) {
			a_out.weights[0][vertex] = 255;
			continue;
		}
		for (size_t i = 0; i < textures.count; ++i) {
			if (layerOf[i] >= 0)
				a_out.weights[layerOf[i]][vertex] = static_cast<uint8_t>(std::lround(fields[i][vertex] / total * 255.0f));
		}
	}

	a_out.active = true;
}

std::shared_ptr<LandscapeSeamsFix::Resources> LandscapeSeamsFix::CreateResources(const Healed& a_healed) const
{
	auto resources = std::make_shared<Resources>();
	const auto& defaults = globals::game::graphicsState->GetRuntimeData();
	auto& truePBR = globals::features::truePBR;

	QuadData data{};
	data.Origin = { static_cast<float>(a_healed.key.x) * QuadSize, static_cast<float>(a_healed.key.y) * QuadSize };
	data.Flags = FlagValid;
	data.ExtraCount = a_healed.extraCount;

	for (uint32_t extra = 0; extra < MaxExtraLayers; ++extra) {
		data.PBRParams[extra] = { 1.0f, 1.0f, 0.04f, 0.0f };
	}

	for (uint32_t extra = 0; extra < a_healed.extraCount; ++extra) {
		auto* landTexture = a_healed.extras[extra];
		// Resolved, as LodTerrain does: a neighbour's texture may never have been set up on loaded land.
		auto* textureSet = Util::ResolveSeasonalSwap(landTexture->textureSet);
		if (textureSet == nullptr)
			continue;

		auto& layer = resources->extras[extra];
		auto& displacement = resources->displacements[extra];
		textureSet->SetTexture(DiffuseTexture, layer[0]);
		textureSet->SetTexture(NormalTexture, layer[1]);

		if (a_healed.pbr) {
			if (const auto* pbrData = truePBR.GetPBRTextureSetData(textureSet)) {
				textureSet->SetTexture(RmaosTexture, layer[2]);
				textureSet->SetTexture(DisplacementTexture, displacement);

				data.Flags |= FlagPbr << extra;
				if (pbrData->glintParameters.enabled)
					data.Flags |= FlagGlint << extra;
				data.PBRParams[extra] = { pbrData->roughnessScale, pbrData->displacementScale, pbrData->specularLevel, 0.0f };
				data.GlintParams[extra] = {
					pbrData->glintParameters.screenSpaceScale,
					40.0f - pbrData->glintParameters.logMicrofacetDensity,
					pbrData->glintParameters.microfacetRoughness,
					pbrData->glintParameters.densityRandomization
				};
				if (layer[2] == nullptr)
					layer[2] = defaults.defaultTextureWhite;
			}
		} else {
			// As Terrain Helper gives the engine's layers their height map; without one the diffuse alpha is the height.
			if (globals::features::terrainHelper.enabled && textureSet->GetTexturePath(DisplacementTexture) != nullptr)
				textureSet->SetTexture(DisplacementTexture, displacement);
			static_assert(MaxExtraLayers == 2, "IsSnow and SpecPower hold one component per borrowed layer");
			(extra == 0 ? data.IsSnow.x : data.IsSnow.y) = landTexture->shaderTextureIndex != 0 ? 1.0f : 0.0f;
			(extra == 0 ? data.SpecPower.x : data.SpecPower.y) = static_cast<float>(static_cast<uint8_t>(landTexture->specularExponent));
		}

		// The engine's stand-ins for a missing map hold no heights.
		if (displacement == defaults.defaultTextureBlack || displacement == defaults.defaultTextureNormalMap)
			displacement = nullptr;
		if (displacement != nullptr)
			data.Flags |= FlagDisplacement << extra;

		if (layer[0] == nullptr)
			layer[0] = defaults.defaultTextureBlack;
		if (layer[1] == nullptr)
			layer[1] = defaults.defaultTextureNormalMap;
	}

	constexpr uint32_t sliceCount = (MaxLayers + 3) / 4;
	constexpr uint32_t sliceBytes = GridVertices * 4;
	std::array<std::array<uint8_t, sliceBytes>, sliceCount> pixels{};
	for (uint32_t layer = 0; layer < MaxLayers; ++layer) {
		auto& slice = pixels[layer / 4];
		const uint32_t channel = layer % 4;
		for (uint32_t vertex = 0; vertex < GridVertices; ++vertex) {
			slice[vertex * 4 + channel] = a_healed.weights[layer][vertex];
		}
	}

	auto* device = globals::d3d::device;

	D3D11_TEXTURE2D_DESC textureDesc{};
	textureDesc.Width = GridSize;
	textureDesc.Height = GridSize;
	textureDesc.MipLevels = 1;
	textureDesc.ArraySize = sliceCount;
	textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	textureDesc.SampleDesc = { 1, 0 };
	textureDesc.Usage = D3D11_USAGE_IMMUTABLE;
	textureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	std::array<D3D11_SUBRESOURCE_DATA, sliceCount> textureData{};
	for (uint32_t slice = 0; slice < sliceCount; ++slice) {
		textureData[slice].pSysMem = pixels[slice].data();
		textureData[slice].SysMemPitch = GridSize * 4;
	}

	winrt::com_ptr<ID3D11Texture2D> texture;
	if (FAILED(device->CreateTexture2D(&textureDesc, textureData.data(), texture.put())))
		return nullptr;
	Util::SetResourceName(texture.get(), "LandscapeSeamsFix::Weights");

	D3D11_SHADER_RESOURCE_VIEW_DESC textureViewDesc{};
	textureViewDesc.Format = textureDesc.Format;
	textureViewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	textureViewDesc.Texture2DArray.MipLevels = 1;
	textureViewDesc.Texture2DArray.ArraySize = sliceCount;
	if (FAILED(device->CreateShaderResourceView(texture.get(), &textureViewDesc, resources->weights.put())))
		return nullptr;
	Util::SetResourceName(resources->weights.get(), "LandscapeSeamsFix::Weights SRV");

	D3D11_BUFFER_DESC bufferDesc{};
	bufferDesc.ByteWidth = sizeof(QuadData);
	bufferDesc.Usage = D3D11_USAGE_IMMUTABLE;
	bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	bufferDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	bufferDesc.StructureByteStride = sizeof(QuadData);

	D3D11_SUBRESOURCE_DATA bufferData{};
	bufferData.pSysMem = &data;

	winrt::com_ptr<ID3D11Buffer> buffer;
	if (FAILED(device->CreateBuffer(&bufferDesc, &bufferData, buffer.put())))
		return nullptr;
	Util::SetResourceName(buffer.get(), "LandscapeSeamsFix::QuadData");

	D3D11_SHADER_RESOURCE_VIEW_DESC bufferViewDesc{};
	bufferViewDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferViewDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	bufferViewDesc.Buffer.NumElements = 1;
	if (FAILED(device->CreateShaderResourceView(buffer.get(), &bufferViewDesc, resources->data.put())))
		return nullptr;
	Util::SetResourceName(resources->data.get(), "LandscapeSeamsFix::QuadData SRV");

	return resources;
}

void LandscapeSeamsFix::Rebuild(const std::vector<QuadKey>& a_keys)
{
	std::vector<Healed> pending;
	pending.reserve(a_keys.size());
	{
		const std::unique_lock lock(mutex);
		for (const auto& key : a_keys) {
			const auto it = quads.find(key);
			if (it == quads.end() || !it->second.grid || !it->second.geometry)
				continue;

			auto& quad = it->second;
			auto& healed = pending.emplace_back();
			healed.key = key;
			healed.generation = ++quad.generation;
			healed.pbr = quad.pbr;
		}
	}

	{
		const std::shared_lock lock(mutex);
		for (auto& healed : pending) {
			const auto it = quads.find(healed.key);
			if (it != quads.end() && it->second.grid && it->second.generation == healed.generation)
				Heal(healed.key, it->second, healed);
		}
	}

	// Most rebuilds around a loading cell end in the blend the quad already has: those keep their resources.
	std::vector<size_t> hashes(pending.size(), 0);
	{
		const std::shared_lock lock(mutex);
		std::erase_if(pending, [&](const Healed& a_healed) {
			const auto it = quads.find(a_healed.key);
			return it == quads.end() || it->second.blendHash == HashBlend(a_healed);
		});
	}

	std::vector<std::shared_ptr<Resources>> built(pending.size());
	for (size_t i = 0; i < pending.size(); ++i) {
		if (pending[i].active)
			built[i] = CreateResources(pending[i]);
		if (built[i])
			hashes[i] = HashBlend(pending[i]);
	}

	{
		const std::unique_lock lock(mutex);
		for (size_t i = 0; i < pending.size(); ++i) {
			const auto it = quads.find(pending[i].key);
			if (it != quads.end() && it->second.generation == pending[i].generation) {
				std::swap(it->second.resources, built[i]);
				it->second.blendHash = hashes[i];
				changedQuads.insert(pending[i].key);
			}
		}
	}
}

void LandscapeSeamsFix::TESObjectLAND_SetupMaterial(RE::TESObjectLAND* a_land)
{
	if (a_land == nullptr || a_land->loadedData == nullptr || a_land->parentCell == nullptr)
		return;

	auto* cell = a_land->parentCell;
	if (!cell->IsExteriorCell())
		return;

	const auto* coordinates = cell->GetCoordinates();
	const auto* worldSpace = cell->GetRuntimeData().worldSpace;
	if (coordinates == nullptr || worldSpace == nullptr)
		return;

	struct LoadedQuad
	{
		QuadKey key;
		Quad quad;
	};
	std::vector<LoadedQuad> loadedNow;
	loadedNow.reserve(4);
	// Asked directly: True PBR's own SetupMaterial detour may assign the PBR property only after this hook returns.
	const bool pbr = globals::features::truePBR.IsPBRLand(a_land);

	for (uint32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
		auto* geometry = GetQuadGeometry(a_land, quadIndex);
		if (geometry == nullptr)
			continue;

		auto& entry = loadedNow.emplace_back();
		entry.key = {
			worldSpace->GetFormID(),
			coordinates->cellX * 2 + static_cast<int32_t>(quadIndex & 1),
			coordinates->cellY * 2 + static_cast<int32_t>(quadIndex >> 1)
		};
		ReadQuad(a_land, quadIndex, entry.quad);
		geometry->IncRefCount();
		entry.quad.geometry = geometry;
		entry.quad.pbr = pbr;
	}

	if (loadedNow.empty())
		return;

	std::vector<QuadKey> keys;
	std::vector<std::shared_ptr<Resources>> staleResources;
	{
		const std::unique_lock lock(mutex);

		// Unloaded quads stay cached so new neighbours can still blend against their borders.
		// Drop the unloaded ones of other worldspaces so the cache holds at most one worldspace.
		const uint32_t worldSpaceID = worldSpace->GetFormID();
		if (worldSpaceID != currentWorldSpace) {
			currentWorldSpace = worldSpaceID;
			std::erase_if(quads, [&](const auto& a_entry) { return a_entry.first.worldSpace != worldSpaceID && a_entry.second.geometry == nullptr; });
		}

		for (auto& entry : loadedNow) {
			auto& quad = quads[entry.key];
			if (quad.geometry != nullptr) {
				loadedQuads.erase(quad.geometry);
				retiredGeometry.push_back(quad.geometry);
			}
			loadedQuads[entry.quad.geometry] = entry.key;

			quad.slots = entry.quad.slots;
			quad.border = entry.quad.border;
			quad.grid = std::move(entry.quad.grid);
			quad.geometry = entry.quad.geometry;
			quad.pbr = entry.quad.pbr;
			// Healed from the previous data, so they must not be bound until Rebuild replaces them.
			staleResources.push_back(std::move(quad.resources));
			// Rebuild skips a quad that has no blend and gets none, so the end of this one is reported here.
			if (std::exchange(quad.blendHash, 0) != 0)
				changedQuads.insert(entry.key);

			keys.push_back(entry.key);
		}

		keys = CollectRebuilds(keys);
	}

	Rebuild(keys);
}

bool LandscapeSeamsFix::AddUnloadedCell(uint32_t a_worldSpace, int32_t a_cellX, int32_t a_cellY, const std::array<BorderQuad, 4>& a_quads)
{
	// Install leaves the fix off without it.
	if (!globals::features::truePBR.loaded)
		return false;

	// As TruePBR::IsPBRLand decides for the whole cell.
	const bool pbr = std::ranges::any_of(a_quads, [](const BorderQuad& a_quad) {
		return std::ranges::any_of(a_quad.slots, [](const RE::TESLandTexture* a_texture) {
			return a_texture != nullptr && globals::features::truePBR.IsPBRTextureSet(Util::ResolveSeasonalSwap(a_texture->textureSet));
		});
	});

	std::vector<QuadKey> keys;
	{
		const std::unique_lock lock(mutex);
		for (int32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
			const QuadKey key{ a_worldSpace, a_cellX * 2 + (quadIndex & 1), a_cellY * 2 + (quadIndex >> 1) };
			const auto [it, added] = quads.try_emplace(key);
			auto& quad = it->second;
			if (added) {
				quad.slots = a_quads[quadIndex].slots;
				quad.border = a_quads[quadIndex].border;
			} else if (quad.geometry != nullptr || quad.pbr == pbr) {
				continue;
			}
			// A new season's textures can change whether an unloaded cell is PBR.
			quad.pbr = pbr;
			keys.push_back(key);
		}
		keys = CollectRebuilds(keys);
	}

	Rebuild(keys);
	return pbr;
}

std::unordered_set<LandscapeSeamsFix::QuadKey, LandscapeSeamsFix::QuadKeyHash> LandscapeSeamsFix::TakeChangedQuads()
{
	const std::unique_lock lock(mutex);
	return std::exchange(changedQuads, {});
}

void LandscapeSeamsFix::Reset()
{
	std::vector<RE::BSGeometry*> released;
	std::vector<std::shared_ptr<Resources>> releasedResources;
	{
		const std::unique_lock lock(mutex, std::try_to_lock);
		if (!lock.owns_lock())
			return;
		released.swap(retiredGeometry);

		for (auto it = loadedQuads.begin(); it != loadedQuads.end();) {
			const auto quadIt = quads.find(it->second);
			if (quadIt == quads.end()) {
				it = loadedQuads.erase(it);
				continue;
			}

			auto& quad = quadIt->second;
			if (quad.geometry == nullptr || quad.geometry != it->first) {
				it = loadedQuads.erase(it);
				continue;
			}

			if (quad.geometry->GetRefCount() <= 1) {
				released.push_back(quad.geometry);
				releasedResources.push_back(std::move(quad.resources));
				quad.geometry = nullptr;
				quad.grid.reset();
				quad.blendHash = 0;
				++quad.generation;
				it = loadedQuads.erase(it);
				continue;
			}

			++it;
		}
	}

	for (auto* geometry : released) {
		geometry->DecRefCount();
	}
}

struct LandscapeSeamsFix::Hooks
{
	struct TESObjectLAND_SetupMaterial
	{
		static bool thunk(RE::TESObjectLAND* a_land)
		{
			const bool result = func(a_land);
			if (result)
				GetInstance().TESObjectLAND_SetupMaterial(a_land);
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShaderProperty_GetRenderPasses
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, std::uint32_t a_renderFlags, RE::BSShaderAccumulator* a_accumulator)
		{
			auto* renderPasses = func(a_property, a_geometry, a_renderFlags, a_accumulator);
			if (renderPasses == nullptr)
				return renderPasses;

			const bool blended = a_property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape) && GetInstance().IsBlended(a_geometry);

			for (auto* pass = renderPasses->head; pass != nullptr; pass = pass->next) {
				if (pass->shader->shaderType.get() != RE::BSShader::Type::Lighting)
					continue;

				auto technique = pass->passEnum - SIE::ShaderCache::LightingTechniqueStart;
				const auto type = SIE::ShaderCache::GetLightingTechnique(technique);
				const bool landscape = type == SIE::ShaderCache::LightingShaderTechniques::MTLand || type == SIE::ShaderCache::LightingShaderTechniques::MTLandLODBlend;

				// Vanilla packs a light count into the seams bit, so it is cleared on every other lighting pass.
				// Only the seams bit is added: BeginTechnique's fallback clears just this bit, so it must
				// leave the quad's own permutation. Borrowed glint layers glint only on quads that already use GLINT.
				if (blended && landscape)
					technique |= SeamsFlag;
				else
					technique &= ~SeamsFlag;
				pass->passEnum = technique + SIE::ShaderCache::LightingTechniqueStart;
			}

			return renderPasses;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			if (a_pass != nullptr && ((a_pass->passEnum - SIE::ShaderCache::LightingTechniqueStart) & SeamsFlag) != 0)
				GetInstance().Bind(a_pass->geometry);
			func(a_shader, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::detour_thunk<TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));
		stl::write_vfunc<0x2A, BSLightingShaderProperty_GetRenderPasses>(RE::VTABLE_BSLightingShaderProperty[0]);
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	}
};

LandscapeSeamsFix& LandscapeSeamsFix::GetInstance()
{
	static LandscapeSeamsFix instance;
	return instance;
}

void LandscapeSeamsFix::Install()
{
	if (!globals::features::truePBR.loaded) {
		logger::warn("[Landscape Seams] True PBR is not loaded, landscape seam blending is disabled.");
		return;
	}

	Hooks::Install();
}
