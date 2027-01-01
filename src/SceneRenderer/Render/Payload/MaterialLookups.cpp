// Resolves the pipelines a publication's tables use from the pipeline lane's catalog, on the scene lane.

#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <iterator>

namespace SceneRenderer::Draws
{
	namespace
	{
		void ResolvePipelineSlot(const SceneTables& a_tables, const PipelineCatalog* a_catalog, Lookups& a_lookups, std::size_t p)
		{
			// A write copies the entry's shared chunk, so unchanged entries must not be written.
			const auto& current = a_lookups.pipelines[p];
			if (!a_tables.PipelineUsed(p)) {
				if (current.setIndex != Lookups::kNone) {
					auto& entry = a_lookups.pipelines.Mutable(p);
					entry.version = a_lookups.NextVersion();
					entry.setIndex = Lookups::kNone;
					entry.reflection.reset();
				}
				return;
			}
			const auto& key = a_tables.pipelines[p];
			const auto* built = a_catalog ? a_catalog->Find(key) : nullptr;
			const std::uint32_t resolved = built ? built->setIndex : Lookups::kNone;
			const auto reflection = built ? built->reflection : nullptr;
			if (current.key == key && current.setIndex == resolved && current.reflection == reflection)
				return;
			auto& entry = a_lookups.pipelines.Mutable(p);
			if (entry.key == key && entry.setIndex != Lookups::kNone && entry.setIndex != resolved)
				++a_lookups.generation;  // a build may hold the old index
			entry.key = key;
			entry.setIndex = resolved;
			entry.reflection = reflection;
			entry.version = a_lookups.NextVersion();
		}

		/** @brief The lane holds exactly the keys posted last, so a key whose last slot left is released. */
		void PostUsedKeys(const SceneTables& a_tables, LookupsResolveState& a_state)
		{
			std::vector<PipelineKey> used;
			for (std::size_t p = 0; p < a_tables.pipelines.size(); ++p)
				if (a_tables.PipelineUsed(p))
					used.push_back(a_tables.pipelines[p]);
			if (used == a_state.postedUsedKeys)
				return;
			a_state.postedUsedKeys = used;
			DrawPipelines::Get().PostUsedKeys(std::move(used));
		}

		/** @brief Every slot when the catalog or lookups instance changed. */
		void ResolveChangedPipelineLookups(const SceneTables& a_tables, const PipelineCatalog* a_catalog, Lookups& a_lookups, LookupsResolveState& a_state)
		{
			DCLF_ZONE("CS.DCLF.Scene.PipelineLookups");
			if (a_lookups.pipelines.size() != a_tables.pipelines.size())
				a_lookups.pipelines.resize(a_tables.pipelines.size());
			const std::uint64_t revision = a_catalog ? a_catalog->revision : 0;
			if (a_state.pipelineCatalog != a_catalog || a_state.pipelineCatalogRevision != revision ||
				a_state.pipelineInstance != a_lookups.instance) {
				a_state.pipelineCatalog = a_catalog;
				a_state.pipelineCatalogRevision = revision;
				a_state.pipelineInstance = a_lookups.instance;
				a_state.pipelineWitness.assign(a_tables.pipelines.size(), ~0ull);
			}
			a_state.pipelineWitness.resize(a_tables.pipelines.size(), ~0ull);
			bool resolved = false;
			for (std::size_t p = 0; p < a_tables.pipelines.size(); ++p) {
				const std::uint32_t binding = p < a_tables.pipelineBindingVersion.size() ? a_tables.pipelineBindingVersion[p] : 0u;
				const std::uint64_t witness = (std::uint64_t(binding) << 1) | (a_tables.PipelineUsed(p) ? 1u : 0u);
				if (a_state.pipelineWitness[p] == witness)
					continue;
				ResolvePipelineSlot(a_tables, a_catalog, a_lookups, p);
				a_state.pipelineWitness[p] = witness;
				resolved = true;
			}
			// A slot's key and used bit move only through a resolve.
			if (resolved)
				PostUsedKeys(a_tables, a_state);
		}

		/** @brief Unique across lookups instances, so a reset never repeats a value the commit last saw. */
		void RetakeShadowMembers(Lookups& a_lookups)
		{
			static std::atomic<std::uint64_t> serials{ 0 };
			a_lookups.shadowInputsSerial = serials.fetch_add(1, std::memory_order_relaxed) + 1;
			++a_lookups.changes;
		}

		/** @brief The cells of casters and raster states a mode no longer draws. The lane may give their indices to other pipelines. */
		void ClearUnusedShadowCells(Lookups& a_lookups, std::uint32_t a_mode, std::span<const std::uint32_t> a_states, std::span<const std::uint8_t> a_slots)
		{
			auto& rows = a_lookups.shadowMapRows[a_mode];
			for (std::uint32_t state = 0; state < rows.size(); ++state) {
				const bool drawn = std::ranges::contains(a_states, state);
				for (std::size_t slot = 0; slot < rows[state].size(); ++slot)
					if (rows[state][slot] != Lookups::kNone && !(drawn && a_slots[slot])) {
						rows[state][slot] = Lookups::kNone;
						++a_lookups.shadowGeneration;
					}
			}
		}
	}

	void ResolveShadowLookups(const SceneTables& a_tables, const PipelineCatalog* a_catalog, const ShadowLookupInputs& a_inputs, LookupsResolveState& a_state,
		Lookups& a_lookups)
	{
		DCLF_ZONE("CS.DCLF.Scene.ShadowLookups");
		// From the catalog the lookups are published with, so the indices and the set agree.
		if (!a_catalog)
			return;
		const auto& modeStates = a_inputs.rasterStates;
		// The same inputs would find the same pipelines again, until the lane releases some. A failed one may be built in a later catalog.
		auto& resolvedFor = a_state.shadowResolvedScratch;
		resolvedFor.clear();
		resolvedFor.push_back(a_lookups.instance);
		resolvedFor.push_back(a_catalog->shadowReleases);
		resolvedFor.push_back((std::uint64_t(a_catalog->occlusionFormat) << 32) | a_catalog->shadowFormat);
		for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
			if (!a_inputs.modes[m])
				continue;
			const auto& keys = IsOcclusionMode(m) ? a_tables.occlusionKeysUsed[OcclusionOfMode(m)] : a_tables.shadowKeysUsed;
			resolvedFor.push_back((std::uint64_t(m) << 32) | (IsOcclusionMode(m) ? a_inputs.occlusionFormats[OcclusionOfMode(m)] : a_inputs.dsvFormat));
			resolvedFor.push_back((std::uint64_t(keys.size()) << 32) | modeStates[m].size());
			for (const auto& key : keys) {
				resolvedFor.push_back((std::uint64_t(key.technique) << 32) | key.rasterFlags);
				resolvedFor.push_back(key.vertexLayout);
			}
			for (const std::uint32_t state : modeStates[m])
				resolvedFor.push_back(state);
		}
		if (resolvedFor == a_state.shadowPipelinesResolvedFor && (!a_state.shadowFailedAtRevision || a_state.shadowFailedAtRevision == a_catalog->revision))
			return;
		bool resolved = true, failed = false, lost = false;
		ankerl::unordered_dense::set<ShadowPipelineKey, ShadowPipelineKeyHash> used;
		std::vector<std::uint8_t> slotUsed;
		// The canonical depth-only technique and no layout, so slots of one output share a bucket.
		for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
			slotUsed.assign(a_lookups.shadowSlotKeys.size(), 0);
			if (!a_inputs.modes[m]) {
				ClearUnusedShadowCells(a_lookups, m, {}, slotUsed);
				continue;
			}
			// The set's pipelines have the declared format of their mode's map.
			const auto& keys = IsOcclusionMode(m) ? a_tables.occlusionKeysUsed[OcclusionOfMode(m)] : a_tables.shadowKeysUsed;
			const DXGI_FORMAT format = IsOcclusionMode(m) ? a_inputs.occlusionFormats[OcclusionOfMode(m)] : a_inputs.dsvFormat;
			const bool inSet = format != DXGI_FORMAT_UNKNOWN && format == (IsOcclusionMode(m) ? a_catalog->occlusionFormat : a_catalog->shadowFormat);
			for (const auto& key : keys) {
				const std::uint32_t technique = ViewPipelineTechnique(key.technique, m);
				const ShadowPipelineKey slotKey{ key.technique, key.rasterFlags, key.vertexLayout };
				auto slotIt = a_lookups.shadowSlots.find(slotKey);
				if (slotIt == a_lookups.shadowSlots.end()) {
					slotIt = a_lookups.shadowSlots.emplace(slotKey, static_cast<std::uint32_t>(a_lookups.shadowSlotKeys.size())).first;
					a_lookups.shadowSlotKeys.push_back(slotKey);
					++a_lookups.shadowGeneration;
				}
				const std::uint32_t slot = slotIt->second;
				if (slot >= slotUsed.size())
					slotUsed.resize(std::size_t(slot) + 1, 0);
				slotUsed[slot] = 1;
				for (const std::uint32_t state : modeStates[m]) {
					// An unculled state draws with its culled state's two-sided pipelines, unless the caster keeps its culling.
					const std::uint32_t culled = a_inputs.CulledStateOf(state);
					const bool unculled = culled && !(key.technique & kShadowKeepsCulling);
					const ShadowPipelineKey viewKey{ technique, slotKey.rasterFlags | (unculled ? kRasterTwoSided : 0u), 0, culled ? culled : state };
					used.insert(viewKey);
					const auto* built = inSet ? a_catalog->FindShadow(viewKey) : nullptr;
					const std::uint32_t index = built ? built->setIndex : Lookups::kNone;
					// A failed key is final for its catalog.
					resolved &= !inSet || (built && (built->setIndex != PipelineCatalog::kNone || built->failed));
					failed |= built && built->failed;
					auto& rows = a_lookups.shadowMapRows[m];
					if (rows.size() <= state) {
						rows.resize(std::size_t(state) + 1);
						++a_lookups.changes;
					}
					auto& row = rows[state];
					if (row.size() <= slot) {
						row.resize(slot + 1, Lookups::kNone);
						++a_lookups.changes;
					}
					// Two modes with the same techniques share the pipeline but not the row.
					if (row[slot] != index) {
						lost |= index == Lookups::kNone;
						row[slot] = index;
						++a_lookups.shadowGeneration;
					}
				}
			}
			ClearUnusedShadowCells(a_lookups, m, modeStates[m], slotUsed);
		}
		// A member without its pipeline is not drawn, so it waits as a new caster would.
		if (lost)
			RetakeShadowMembers(a_lookups);
		if (used != a_state.postedShadowKeys) {
			DrawPipelines::Get().PostUsedShadowKeys(used.values());
			a_state.postedShadowKeys = std::move(used);
		}
		// Swapped so the scratch keeps its buffer.
		a_state.shadowFailedAtRevision = failed ? a_catalog->revision : 0;
		if (resolved)
			std::swap(a_state.shadowPipelinesResolvedFor, resolvedFor);
		else
			a_state.shadowPipelinesResolvedFor.clear();
	}
}

namespace SceneRenderer
{
	void IndirectDraws::ResolveLookups(const SceneTables& a_tables, const PipelineCatalog* a_catalog, Lookups& a_lookups, LookupsResolveState& a_state)
	{
		if (!impl)
			return;
		if (EngineShaders::Lighting() && ShaderPrograms::Get().Enabled()) {
			Draws::ResolveChangedPipelineLookups(a_tables, a_catalog, a_lookups, a_state);
		}
		auto inputs = impl->shadowEngine->shadowLookupInputs.Load();
		if (inputs && !inputs->enabled)
			inputs.reset();
		// Together with the resolution below, so readiness and pipelines agree. The held one stays alive, so the pointer compare is exact.
		if (a_lookups.shadowInputs.get() != static_cast<const void*>(inputs.get())) {
			a_lookups.shadowInputs = inputs;
			Draws::RetakeShadowMembers(a_lookups);
		}
		if (!inputs || a_tables.shadowTechnique.size() != a_tables.objects.size())
			return;
		ResolveShadowLookups(a_tables, a_catalog, *inputs, a_state, a_lookups);
	}

	void IndirectDraws::PostLookupInputs()
	{
		if (!impl)
			return;
		// Before the scene work runs.
		DCLF::GpuTextures::Get().PublishImportContext();
		UpdateShadowCapability();
		// From the engine target set's declarations at setup (DeclaredTargets). It never changes.
		auto& engine = *impl->shadowEngine;
		engine.pipelineShadowFormat = DrawPipelines::Get().ShadowFormat();
		auto& views = engine.lastShadow;
		ShadowLookupInputs inputs;
		inputs.enabled = views.known && TicketUtilityShader();
		if (inputs.enabled) {
			inputs.modes = views.modes;
			inputs.rasterStates = views.rasterStates;
			inputs.dsvFormat = views.dsvFormat;
			inputs.occlusionFormats = engine.OcclusionFormats();
			inputs.twoSidedStates = engine.twoSidedStates;
		}
		if (inputs == engine.postedShadowLookups)
			return;
		engine.postedShadowLookups = inputs;
		engine.shadowLookupInputs.Publish(std::make_shared<const ShadowLookupInputs>(std::move(inputs)));
	}
}
