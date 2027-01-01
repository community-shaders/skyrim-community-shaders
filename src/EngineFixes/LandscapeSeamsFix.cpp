#include "LandscapeSeamsFix.h"
#include "Diagnostics/Capture/Helpers.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"

#include "Features/TerrainHelper.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/FormReload.h"
#include "Utils/Game.h"

namespace
{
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

	RE::BSGeometry* GetQuadGeometry(const RE::TESObjectLAND* a_land, uint32_t a_quad)
	{
		auto* node = a_land->loadedData->mesh[a_quad];
		if (node == nullptr)
			return nullptr;
		const auto& children = node->GetChildren();
		return children.empty() ? nullptr : static_cast<RE::BSGeometry*>(children[0].get());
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

		ForEachBorderVertex([&](int x, int y) {
			for (uint32_t layer = 0; layer < LandscapeSeamsFix::EngineLayers; ++layer)
				a_out.border[layer][PerimeterIndex(x, y)] = grid[layer][VertexIndex(x, y)];
		});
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

std::shared_ptr<const LandscapeSeamsFix::Resources> LandscapeSeamsFix::CaptureResources(RE::BSGeometry* a_geometry)
{
	const std::shared_lock lock(mutex);
	const auto loadedIt = loadedQuads.find(a_geometry);
	if (loadedIt == loadedQuads.end())
		return nullptr;
	const auto quadIt = quads.find(loadedIt->second);
	return quadIt != quads.end() ? quadIt->second.resources : nullptr;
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
	// The land that lent a texture may be gone, so these can be its last references. The build lane and the scene lane let go of
	// them too, but an engine texture's destructor belongs on the main thread.
	auto resources = std::shared_ptr<Resources>(new Resources(), [](Resources* a_resources) {
		Snapshot::Retire::PushOwner(std::shared_ptr<Resources>(a_resources));
	});
	const auto& defaults = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData();
	auto& truePBR = globals::features::truePBR;

	QuadData data{};
	data.Origin = float2{ static_cast<float>(a_healed.key.x) * QuadSize, static_cast<float>(a_healed.key.y) * QuadSize };
	data.Flags = FlagValid;
	data.ExtraCount = a_healed.extraCount;

	for (uint32_t extra = 0; extra < MaxExtraLayers; ++extra) {
		data.PBRParams[extra] = float4{ 1.0f, 1.0f, 0.04f, 0.0f };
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
				data.PBRParams[extra] = float4{ pbrData->roughnessScale, pbrData->displacementScale, pbrData->specularLevel, 0.0f };
				data.GlintParams[extra] = float4{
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

	for (uint32_t layer = 0; layer < MaxLayers; ++layer) {
		for (uint32_t vertex = 0; vertex < GridVertices; ++vertex)
			resources->weights[vertex][layer / 4] |= static_cast<uint32_t>(a_healed.weights[layer][vertex]) << (layer % 4 * 8);
	}

	resources->quad = data;

	return resources;
}

void LandscapeSeamsFix::Rebuild(const std::vector<QuadKey>& a_keys)
{
	std::vector<Healed> pending;
	pending.reserve(a_keys.size());
	{
		const std::shared_lock lock(mutex);
		for (const auto& key : a_keys) {
			const auto it = quads.find(key);
			if (it == quads.end() || !it->second.grid || !it->second.geometry)
				continue;

			const auto& quad = it->second;
			auto& healed = pending.emplace_back();
			healed.key = key;
			healed.generation = quad.generation;
			healed.pbr = quad.pbr;
			Heal(key, quad, healed);
			healed.hash = HashBlend(healed);
			// Most rebuilds around a loading cell end in the blend the quad already has: those keep their resources.
			if (healed.hash == quad.blendHash)
				pending.pop_back();
		}
	}
	if (pending.empty())
		return;

	std::vector<std::shared_ptr<Resources>> built(pending.size());
	for (size_t i = 0; i < pending.size(); ++i)
		if (pending[i].active)
			built[i] = CreateResources(pending[i]);

	// `built` goes after the lock and takes the replaced resources with it.
	const std::unique_lock lock(mutex);
	bool changed = false;
	for (size_t i = 0; i < pending.size(); ++i) {
		const auto it = quads.find(pending[i].key);
		// Land that was set up or released meanwhile has another generation, and this blend is of its old data.
		if (it == quads.end() || it->second.generation != pending[i].generation)
			continue;
		it->second.blendHash = built[i] ? pending[i].hash : 0;
		std::swap(it->second.resources, built[i]);
		changed = true;
	}
	if (changed)
		changes.fetch_add(1, std::memory_order_release);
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
		entry.quad.geometry.reset(geometry);
		entry.quad.pbr = pbr;
	}

	if (loadedNow.empty())
		return;

	std::vector<QuadKey> keys;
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
				loadedQuads.erase(quad.geometry.get());
				Snapshot::Retire::Release(std::move(quad.geometry));
			}
			loadedQuads[entry.quad.geometry.get()] = entry.key;

			quad.slots = entry.quad.slots;
			quad.border = entry.quad.border;
			quad.grid = std::move(entry.quad.grid);
			quad.geometry = std::move(entry.quad.geometry);
			quad.pbr = entry.quad.pbr;
			// A rebuild already under way read the previous data.
			++quad.generation;
			// Healed from the previous data, so they must not be bound until Rebuild replaces them.
			quad.resources.reset();
			quad.blendHash = 0;

			keys.push_back(entry.key);
		}
		changes.fetch_add(1, std::memory_order_release);

		keys = CollectRebuilds(keys);
	}

	QueueRebuild(keys);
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

	if (!keys.empty())
		QueueRebuild(keys);
	return pbr;
}

void LandscapeSeamsFix::QueueRebuild(const std::vector<QuadKey>& a_keys)
{
	// One lane pass at a time, at low priority. Each quad draws without seams until its pass binds them.
	static auto& lane = RenderGraph::Frame::MakeLane({ "landscape seams build", RenderGraph::Frame::Executor::Background, org::async::TaskDispatch::Cpu },
		[] { GetInstance().DrainRebuilds(); });
	{
		const std::scoped_lock lock(queueMutex);
		queuedKeys.insert(a_keys.begin(), a_keys.end());
	}
	(void)lane.Notify();
}

void LandscapeSeamsFix::DrainRebuilds()
{
	const Util::FormReload::Reading reading;
	std::vector<QuadKey> keys;
	{
		const std::scoped_lock lock(queueMutex);
		keys.assign(queuedKeys.begin(), queuedKeys.end());
		queuedKeys.clear();
	}
	// The quads are forgotten while the game replaces its forms.
	if (reading && !keys.empty())
		Rebuild(keys);
}

void LandscapeSeamsFix::Forget()
{
	{
		const std::scoped_lock lock(queueMutex);
		queuedKeys.clear();
	}
	const std::unique_lock lock(mutex);
	for (auto& [key, quad] : quads)
		Snapshot::Retire::Release(std::move(quad.geometry));
	quads.clear();
	loadedQuads.clear();
	currentWorldSpace = 0;
	changes.fetch_add(1, std::memory_order_release);
}

void LandscapeSeamsFix::TESObjectLAND_Release3D(const RE::TESObjectLAND* a_land)
{
	if (a_land == nullptr || a_land->loadedData == nullptr)
		return;
	const std::unique_lock lock(mutex);
	bool changed = false;
	for (uint32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
		auto loadedIt = loadedQuads.find(GetQuadGeometry(a_land, quadIndex));
		if (loadedIt == loadedQuads.end())
			loadedIt = loadedQuads.find(a_land->loadedData->geom[quadIndex].get());
		if (loadedIt == loadedQuads.end())
			continue;
		if (const auto quadIt = quads.find(loadedIt->second); quadIt != quads.end() && quadIt->second.geometry.get() == loadedIt->first) {
			auto& quad = quadIt->second;
			Snapshot::Retire::Release(std::move(quad.geometry));
			quad.resources.reset();
			quad.grid.reset();
			quad.blendHash = 0;
			++quad.generation;
		}
		loadedQuads.erase(loadedIt);
		changed = true;
	}
	if (changed)
		changes.fetch_add(1, std::memory_order_release);
}

std::string LandscapeSeamsFix::DescribeQuads()
{
	// A quad's weights at one vertex, by texture: its blend's, or its own without one.
	using Mix = std::vector<std::pair<const RE::TESLandTexture*, float>>;
	const auto mixAt = [](const Quad& a_quad, uint32_t a_vertex) {
		Mix mix;
		float total = 0.0f;
		for (uint32_t layer = 0; layer < MaxLayers; ++layer) {
			if (!a_quad.resources && layer >= EngineLayers)
				break;
			const auto* texture = layer < EngineLayers ? a_quad.slots[layer] : a_quad.extras[layer - EngineLayers];
			const float weight = a_quad.resources ? static_cast<float>((a_quad.resources->weights[a_vertex][layer / 4] >> (layer % 4 * 8)) & 0xFFu) :
			                                        static_cast<float>((*a_quad.grid)[layer][a_vertex]);
			if (!texture || weight == 0.0f)
				continue;
			// Layers can share a texture.
			if (const auto it = std::ranges::find(mix, texture, &Mix::value_type::first); it != mix.end())
				it->second += weight;
			else
				mix.emplace_back(texture, weight);
			total += weight;
		}
		for (auto& [texture, weight] : mix)
			weight /= total;
		return mix;
	};
	const auto difference = [](const Mix& a_left, const Mix& a_right) {
		const auto weightOf = [](const Mix& a_mix, const RE::TESLandTexture* a_texture) {
			float sum = 0.0f;
			for (const auto& [texture, weight] : a_mix)
				sum += texture == a_texture ? weight : 0.0f;
			return sum;
		};
		// The part of the ground that is another texture on the other side.
		float shared = 0.0f;
		for (const auto& [texture, weight] : a_left)
			shared += std::min(weight, weightOf(a_right, texture));
		return 1.0f - shared;
	};
	const auto nameOf = [](const RE::TESLandTexture* a_texture) {
		const char* path = a_texture->textureSet ? a_texture->textureSet->GetTexturePath(DiffuseTexture) : nullptr;
		return fmt::format("{:08X} {}", a_texture->GetFormID(), path ? path : "");
	};

	std::unordered_set<uint64_t> drawnQuads;
	const auto placeOf = [](int32_t a_x, int32_t a_y) { return (uint64_t{ static_cast<uint32_t>(a_x) } << 32) | static_cast<uint32_t>(a_y); };
	if (drawn)
		for (const auto& quad : drawn->quads)
			drawnQuads.insert(placeOf(quad.x, quad.y));

	json list = json::array();
	const std::shared_lock lock(mutex);
	for (const auto& [key, quad] : quads) {
		if (!quad.geometry || !quad.grid)
			continue;
		json entry;
		entry["cell"] = { key.x >> 1, key.y >> 1 };
		entry["quad"] = (key.x & 1) | ((key.y & 1) << 1);
		entry["pbr"] = quad.pbr;
		// A blend that is made and not drawn is the scene renderer's to explain.
		entry["blend"] = quad.resources != nullptr;
		entry["drawn"] = drawnQuads.contains(placeOf(key.x, key.y));
		json textures = json::array();
		for (const auto* texture : quad.slots)
			textures.push_back(texture ? json(nameOf(texture)) : json(nullptr));
		entry["textures"] = std::move(textures);
		json borrowed = json::array();
		for (const auto* texture : quad.extras)
			if (quad.extrasValid && texture)
				borrowed.push_back(nameOf(texture));
		entry["borrowed"] = std::move(borrowed);
		json borders = json::object();
		for (const auto& [name, dx, dy] : { std::tuple{ "west", -1, 0 }, std::tuple{ "east", 1, 0 }, std::tuple{ "south", 0, -1 }, std::tuple{ "north", 0, 1 } }) {
			const auto it = quads.find(QuadKey{ key.worldSpace, key.x + dx, key.y + dy });
			if (it == quads.end() || !it->second.geometry || !it->second.grid)
				continue;
			float most = 0.0f, sum = 0.0f;
			for (uint32_t i = 0; i < GridSize; ++i) {
				const uint32_t x = dx == 0 ? i : dx < 0 ? 0u :
				                                          GridSize - 1;
				const uint32_t y = dy == 0 ? i : dy < 0 ? 0u :
				                                          GridSize - 1;
				const uint32_t otherX = dx ? GridSize - 1 - x : x, otherY = dy ? GridSize - 1 - y : y;
				const float apart = difference(mixAt(quad, y * GridSize + x), mixAt(it->second, otherY * GridSize + otherX));
				most = std::max(most, apart);
				sum += apart;
			}
			borders[name] = { { "most", most }, { "mean", sum / GridSize } };
		}
		entry["borderDifference"] = std::move(borders);
		list.push_back(std::move(entry));
	}
	return json{ { "quads", std::move(list) } }.dump(1);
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

	/// The end of a land record's 3D: the unload of its loaded data, its only caller.
	struct TESObjectLAND_Release3D
	{
		static void thunk(RE::TESObjectLAND* a_land)
		{
			GetInstance().TESObjectLAND_Release3D(a_land);
			func(a_land);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static bool Install()
	{
		// The release first: setup keeps each quad's geometry until the release lets go of it.
		stl::detour_thunk<TESObjectLAND_Release3D>(REL::RelocationID(18335, 18751));
		if (!TESObjectLAND_Release3D::func.address())
			return false;
		stl::detour_thunk<TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));
		return TESObjectLAND_SetupMaterial::func.address() != 0;
	}
};

LandscapeSeamsFix& LandscapeSeamsFix::GetInstance()
{
	// Never destroyed: nothing may release engine objects while the process is torn down.
	static auto* instance = new LandscapeSeamsFix;
	return *instance;
}

EngineFix::Result LandscapeSeamsFix::Install()
{
	if (!globals::features::truePBR.loaded) {
		logger::warn("[Landscape Seams] True PBR is not loaded, landscape seam blending is disabled.");
		return Result::NotNeeded;
	}

	if (!Hooks::Install())
		return Refuse("the land material's setup or release could not be hooked");
	// After as well: the game may have set up land that was still loading before it freed the forms.
	const auto forget = [] { GetInstance().Forget(); };
	Diagnostics::Capture::RegisterSnapshot("landscape-seams.json", Diagnostics::Capture::Thread::Game, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return GetInstance().DescribeQuads(); });
	Util::FormReload::Register({ .name = "landscape seams", .drop = forget, .reload = forget });
	return Result::Applied;
}

bool LandscapeSeamsFix::RegisterHolders()
{
	Snapshot::Holders::Register({ .name = "LandscapeSeams.Quads", .bound = Snapshot::Holders::Bound::Process, .side = Snapshot::Holders::Side::Any, .count = [] {
									 auto& fix = GetInstance();
									 std::shared_lock lock(fix.mutex);
									 return Snapshot::Holders::Count{ .items = fix.quads.size() };
								 },
		.limit = "one worldspace's quads: a worldspace change drops the unloaded quads of the others",
		.holds = "a land quad's texture slots, border and weights, kept after it unloads so a new neighbour blends against it" });
	Snapshot::Holders::Register({ .name = "LandscapeSeams.LoadedQuads", .bound = Snapshot::Holders::Bound::Record, .side = Snapshot::Holders::Side::Any, .count = [] {
									 auto& fix = GetInstance();
									 std::shared_lock lock(fix.mutex);
									 return Snapshot::Holders::Count{ .items = fix.loadedQuads.size() };
								 },
		.holds = "a loaded land quad's geometry, held until the game releases the land's 3D" });
	return true;
}

namespace
{
	[[maybe_unused]] const bool g_landscapeSeamsHolders = LandscapeSeamsFix::RegisterHolders();
}
