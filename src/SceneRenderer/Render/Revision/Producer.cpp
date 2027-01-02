// The revision producer, on the snapshot builder. MakeRevision makes a revision's shapes and latches from a publication and the
// posted RevisionInputs, then AssembleRevision seals them.

#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Readback/FoliageDemand.h"
#include "SceneRenderer/Render/Resources/FoliageLayout.h"
#include "SceneRenderer/Render/Resources/FrameRecords.h"
#include "Utils/Hash.h"
#include "Utils/Zones.h"

namespace SceneRenderer
{
	namespace Draws
	{
		void PlanZBuckets(const MainLayout& a_layout, const Lookups& a_lookups, const SceneTables& a_tables, const IndirectState& a_indirect, ZBucketPlan& a_out)
		{
			const auto slots = static_cast<std::uint32_t>(a_layout.zBucketCapacity.size());
			const auto& groups = a_indirect.zGroups;
			const auto& keys = a_tables.pipelines;
			a_out.map.assign(slots, kNoBucket);
			a_out.calls.clear();
			std::vector<std::uint32_t> groupBucket(a_indirect.zPipelines.size(), kNoBucket);
			// The opaque ones first: their depth rejects the alpha-tested surfaces behind them before those run their pixel stage, and an opaque
			// draw runs none.
			for (const bool alphaTested : { false, true }) {
				for (std::uint32_t p = 0; p < slots; ++p) {
					if (!a_layout.zBucketCapacity[p] || p >= a_lookups.pipelines.size() || p >= keys.size())
						continue;
					const auto& entry = a_lookups.pipelines[p];
					if (entry.setIndex == Lookups::kNone || !(entry.key == keys[p]) || entry.setIndex >= groups.size())
						continue;
					if (!Extensions::FamilyRules(keys[p].rasterFlags).depthSegment)
						continue;
					const std::uint32_t group = groups[entry.setIndex];
					if ((a_indirect.zAlphaTested[group] != 0) != alphaTested)
						continue;
					auto& bucket = groupBucket[group];
					// Terrain group 1 gets a twin bucket right after its own, for its near blocks. BuildDrawsCS relies on it.
					const bool terrain = RasterTerrainGroup(keys[p].rasterFlags) == 1;
					if (bucket == kNoBucket) {
						bucket = a_out.Buckets();
						a_out.calls.push_back({ bucket, 0u, 0u, a_indirect.zPipelines[group] });
						if (terrain)
							a_out.calls.push_back({ bucket + 1, 0u, 0u, a_indirect.zPipelines[group], true });
					}
					a_out.calls[bucket].capacity += a_layout.zBucketCapacity[p];
					if (terrain)
						a_out.calls[bucket + 1].capacity += a_layout.zBucketCapacity[p];
					a_out.map[p] = terrain ? (bucket | kBucketTerrainPair) : bucket;
					if (!terrain && group < a_indirect.zFoliageIds.size() && a_indirect.zFoliageIds[group].valid()) {
						a_out.calls[bucket].foliageIds = a_indirect.zFoliageIds[group];
						a_out.map[p] |= FoliageLayout::kZBucketFoliage;
					}
				}
			}
			const std::uint32_t buckets = a_out.Buckets();
			a_out.table.assign(std::size_t(buckets) * 4, 0u);
			std::uint32_t first = 0;
			for (std::uint32_t b = 0; b < buckets; ++b) {
				auto& call = a_out.calls[b];
				call.first = first;
				a_out.table[2 * b] = first;
				a_out.table[2 * b + 1] = call.capacity;
				// Phase 2's ranges come after the first draw range.
				a_out.table[2 * (buckets + b)] = first + a_layout.sequenceDraws;
				a_out.table[2 * (buckets + b) + 1] = call.capacity;
				first += call.capacity;
			}
		}

		namespace
		{
			/** @brief Whether the colour segment's main, terrain or decal buckets draw a slot. */
			bool SlotPlainDrawn(const Lookups& a_lookups, const SceneTables& a_tables, const IndirectState& a_indirect, std::uint32_t a_slot)
			{
				if (a_slot >= a_lookups.pipelines.size() || a_slot >= a_tables.pipelines.size())
					return false;
				const auto& entry = a_lookups.pipelines[a_slot];
				const auto& key = a_tables.pipelines[a_slot];
				if (entry.setIndex == Lookups::kNone || !(entry.key == key) || entry.setIndex >= a_indirect.plainColour.size() || !a_indirect.plainColour[entry.setIndex].valid())
					return false;
				const std::uint32_t flags = key.rasterFlags;
				return !Extensions::FamilyRules(flags).deferredRanges && (!RasterForward(flags) || RasterDecalGroup(flags));
			}

			/** @brief A section of the plain bucket map: its bucket count at a_header, then each set's bucket and each bucket's range. */
			void AppendMapSection(std::vector<std::uint32_t>& a_map, std::uint32_t a_header, const std::vector<std::uint32_t>& a_bucketOf, const auto& a_buckets)
			{
				a_map[a_header] = static_cast<std::uint32_t>(a_buckets.size());
				a_map.insert(a_map.end(), a_bucketOf.begin(), a_bucketOf.end());
				for (const auto& bucket : a_buckets) {
					a_map.push_back(bucket.first);
					a_map.push_back(bucket.capacity);
				}
			}

			void LayOutPlainBuckets(const MainLayout& a_layout, const IndirectState& a_indirect, std::span<const std::uint32_t> a_mainSets,
				std::span<const std::uint32_t> a_terrainSets, std::span<const std::uint32_t> a_terrainGroups, std::span<const std::uint32_t> a_decalGroups,
				std::span<const std::uint64_t> a_decalPasses, PlainBucketPlan& a_plan)
			{
				const std::size_t sets = a_indirect.plainColour.size();
				a_plan.map.assign(kPlainMapHeaderWords, 0u);
				a_plan.map[0] = static_cast<std::uint32_t>(sets);
				const auto plan = [&](std::span<const std::uint32_t> a_sets, std::span<const std::uint32_t> a_groups, std::span<std::uint32_t> a_firsts,
									  std::vector<PlainBucketPlan::PlainBucket>& a_buckets, std::uint32_t a_header) {
					a_buckets.clear();
					if (std::ranges::none_of(a_sets, [](std::uint32_t a_capacity) { return a_capacity != 0; }))
						return;
					std::vector<std::uint32_t> bucketOf(sets, kNoBucket);
					for (std::uint32_t g = 0; g < a_firsts.size(); ++g)
						for (std::uint32_t set = 0; set < a_sets.size(); ++set) {
							const std::uint32_t group = a_groups.empty() ? 0u : a_groups[set];
							if (!a_sets[set] || group != (a_groups.empty() ? 0u : g + 1))
								continue;
							bucketOf[set] = static_cast<std::uint32_t>(a_buckets.size());
							a_buckets.push_back({ set, a_firsts[g], a_sets[set], group });
							a_firsts[g] += a_sets[set];
						}
					AppendMapSection(a_plan.map, a_header, bucketOf, a_buckets);
				};
				std::array<std::uint32_t, 1> mainFirst{ 0u };
				std::array<std::uint32_t, kTerrainGroups> terrainFirsts{ a_layout.sequenceDraws, a_layout.sequenceDraws + a_layout.terrainCapacity[0] };
				plan(a_mainSets, {}, mainFirst, a_plan.main, 1);
				// The foliage compute's tables have room for the first of these buckets.
				const std::size_t mainRows = a_plan.map.size() - 2 * a_plan.main.size();
				for (std::size_t b = 0; b < std::min<std::size_t>(a_plan.main.size(), FoliageLayout::kBuckets); ++b)
					if (LightsFoliage(a_indirect, a_plan.main[b].set))
						a_plan.map[mainRows + 2 * b + 1] |= FoliageLayout::kMainBucketFoliage;
				plan(a_terrainSets, a_terrainGroups, terrainFirsts, a_plan.terrain, 2);
				// Two sub-ranges per decal bucket: BuildDraws appends to the first, and the sort writes the second, which is drawn.
				a_plan.decals.clear();
				a_plan.decalRanges = 0;
				if (std::ranges::any_of(a_decalGroups, [](std::uint32_t a_group) { return a_group != 0; })) {
					std::vector<std::uint32_t> bucketOf(sets, kNoBucket);
					// As the engine does, so a face's paint goes under its brows and beard.
					std::vector<std::uint32_t> order;
					for (std::uint32_t set = 0; set < a_decalGroups.size(); ++set)
						if (a_decalGroups[set])
							order.push_back(set);
					std::ranges::sort(order, {}, [&](std::uint32_t a_set) { return std::tuple{ a_decalGroups[a_set], a_decalPasses[a_set], a_set }; });
					for (const std::uint32_t set : order) {
						bucketOf[set] = static_cast<std::uint32_t>(a_plan.decals.size());
						a_plan.decals.push_back({ set,
							static_cast<std::uint32_t>(2ull * a_layout.sequenceDraws + std::uint64_t(a_plan.decalRanges) * a_layout.sequenceDecals),
							a_layout.sequenceDecals, a_decalGroups[set] });
						a_plan.decalRanges += 2;
					}
					AppendMapSection(a_plan.map, 3, bucketOf, a_plan.decals);
				}
			}

			/**
			 * @brief A bucket per pipeline set the deferred families use. A range's sequences follow the refraction range, Range0 first. BuildDraws
			 * drops and counts the draws of a set index without a deferred pipeline.
			 */
			void PlanDeferredRanges(const MainLayout& a_layout, const Lookups& a_lookups, const SceneTables& a_tables, const IndirectState& a_indirect, PlainBucketPlan& a_plan)
			{
				for (auto& range : a_plan.deferred)
					range.clear();
				const auto slots = static_cast<std::uint32_t>(std::min(a_layout.slotCapacity.size(), a_tables.pipelines.size()));
				const auto sets = static_cast<std::uint32_t>(a_indirect.plainColour.size());
				std::uint64_t first = std::uint64_t(a_layout.sequenceDraws) + a_layout.terrainCapacity[0] + a_layout.terrainCapacity[1];
				std::uint32_t countWord = static_cast<std::uint32_t>(a_plan.main.size() + a_plan.terrain.size() + a_plan.decals.size());
				std::uint32_t missing = kNoBucket, missingRange = 0;
				for (std::uint32_t r = 0; r < kDeferredRanges; ++r) {
					auto& buckets = a_plan.deferred[r];
					for (std::uint32_t p = 0; p < slots; ++p) {
						const auto& key = a_tables.pipelines[p];
						if (!a_layout.slotCapacity[p] || !Extensions::FamilyRules(key.rasterFlags).deferredRanges || p >= a_lookups.pipelines.size())
							continue;
						const auto& entry = a_lookups.pipelines[p];
						if (entry.setIndex == Lookups::kNone || !(entry.key == key) || entry.setIndex >= sets)
							continue;
						const auto draws = Extensions::DeferredDrawsOf(key);
						if (!((draws.ranges >> r) & 1u))
							continue;
						const auto& pipelines = a_indirect.deferred[r];
						if (entry.setIndex >= pipelines.size() || !pipelines[entry.setIndex].valid()) {
							missing = entry.setIndex;
							missingRange = r;
							continue;
						}
						buckets.push_back({ entry.setIndex, 0u, a_layout.slotCapacity[p], 0u, draws.stencilRef[r], pipelines[entry.setIndex], a_indirect.deferredAlternate[r][entry.setIndex] });
					}
					// The engine sorts a batch's passes by pass id.
					std::ranges::sort(buckets, [](const DeferredCall& a_left, const DeferredCall& a_right) {
						return a_left.stencilRef != a_right.stencilRef ? a_left.stencilRef < a_right.stencilRef : a_left.set < a_right.set;
					});
					std::uint64_t at = first;
					for (auto& bucket : buckets) {
						bucket.first = static_cast<std::uint32_t>(at);
						bucket.countWord = countWord++;
						at += bucket.capacity;
					}
					first += a_layout.deferredCapacity[r];
					if (buckets.empty())
						continue;
					std::vector<std::uint32_t> bucketOf(sets, kNoBucket);
					for (std::size_t b = 0; b < buckets.size(); ++b)
						bucketOf[buckets[b].set] = static_cast<std::uint32_t>(b);
					AppendMapSection(a_plan.map, DeferredMapHeaderWord(r), bucketOf, buckets);
				}
				static std::atomic<std::uint64_t> lastMissing{ ~0ull };
				const std::uint64_t outcome = missing == kNoBucket ? ~0ull : (std::uint64_t(missingRange) << 32) | missing;
				if (lastMissing.exchange(outcome, std::memory_order_relaxed) != outcome && missing != kNoBucket)
					logger::warn("[DCLF] deferred range {}: set index {} has draws and no deferred pipeline; its draws are dropped until it has one", missingRange, missing);
			}
		}

		void PlanPlainBuckets(const MainLayout& a_layout, const Lookups& a_lookups, const SceneTables& a_tables, const IndirectState& a_indirect, PlainBucketPlan& a_out)
		{
			a_out = {};
			const std::size_t sets = a_indirect.plainColour.size();
			std::vector<std::uint32_t> mainSets(sets, 0u), terrainSets(sets, 0u), terrainGroups(sets, 0u), decalGroups(sets, 0u);
			std::vector<std::uint64_t> decalPasses(sets, ~0ull);
			const auto slots = static_cast<std::uint32_t>(std::min(a_layout.slotCapacity.size(), a_tables.pipelines.size()));
			for (std::uint32_t p = 0; p < slots; ++p) {
				if (!SlotPlainDrawn(a_lookups, a_tables, a_indirect, p))
					continue;
				// Must route as BuildDrawsCS does by object flags.
				const auto& key = a_tables.pipelines[p];
				const std::uint32_t set = a_lookups.pipelines[p].setIndex;
				if (const std::uint32_t decal = RasterDecalGroup(key.rasterFlags)) {
					decalGroups[set] = decal;
					// The engine's Effect passes are numbered below the Lighting ones.
					decalPasses[set] = std::min(decalPasses[set], (std::uint64_t(key.rasterFlags & kRasterEffect ? 0u : 1u) << 32) | key.passDescriptor);
				} else if (const std::uint32_t terrain = RasterTerrainGroup(key.rasterFlags)) {
					terrainSets[set] += a_layout.slotCapacity[p];
					terrainGroups[set] = terrain;
				} else
					mainSets[set] += a_layout.slotCapacity[p];
			}
			LayOutPlainBuckets(a_layout, a_indirect, mainSets, terrainSets, terrainGroups, decalGroups, decalPasses, a_out);
			PlanDeferredRanges(a_layout, a_lookups, a_tables, a_indirect, a_out);
			static std::atomic<std::uint64_t> lastBuckets{ ~0ull };
			const std::uint64_t buckets = std::uint64_t(a_out.main.size()) | (std::uint64_t(a_out.terrain.size()) << 16) | (std::uint64_t(a_out.decals.size()) << 32);
			if (lastBuckets.exchange(buckets, std::memory_order_relaxed) != buckets)
				logger::info("[DCLF] plain buckets: main {}, terrain {}, decals {} (of {} set indices, {} with main slots)", a_out.main.size(),
					a_out.terrain.size(), a_out.decals.size(), sets,
					std::ranges::count_if(mainSets, [](std::uint32_t a_capacity) { return a_capacity != 0; }));
		}

		bool PassFrame::SameShape(const PassFrame& o) const { return !DifferingField(*this, o); }

		std::vector<LatchedCopy> MainLatchedLayout(const Resources& a_resources, bool a_depthOnly, const FrameBlockSizes& a_blocks, std::uint32_t a_buckets,
			std::uint32_t a_plainWords)
		{
			std::vector<LatchedCopy> out;
			const auto targets = a_resources.latchedTargets.load(std::memory_order_acquire);
			std::size_t used = 0;
			// A target the passes did not declare is staged, not latched. Must match LatchedUploads.
			auto add = [&](const void* a_key, std::size_t a_bytes, std::uint64_t a_offset) {
				if (!a_key || !a_bytes || !targets || std::find(targets->begin(), targets->end(), a_key) == targets->end())
					return;
				const std::size_t at = (used + 15) & ~std::size_t(15);
				out.push_back({ a_key, static_cast<std::uint32_t>(at), static_cast<std::uint32_t>(a_bytes), a_offset });
				used = at + a_bytes;
			};
			// Must follow CommitMainPayload's order.
			const void* constants = a_resources.frameConstants.get();
			if (!a_depthOnly)
				for (const auto& frameBuffer : a_resources.frameBuffers)
					if (frameBuffer.copy)
						add(frameBuffer.copy.get(), std::size_t(frameBuffer.elements) * frameBuffer.stride, 0);
			add(constants, sizeof(DrawBindings), std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes);
			for (std::uint32_t slot = 0; slot < kConstantBufferRegisters; ++slot) {
				add(constants, a_blocks.vs[slot], FrameSlotOffset(false, slot));
				add(constants, a_blocks.ps[slot], FrameSlotOffset(true, slot));
			}
			auto addConstants = [&](std::size_t a_bytes, std::uint64_t a_offset) { add(constants, a_bytes, a_offset); };
			FrameRowWrites([](void* a_add, std::size_t a_bytes, std::uint64_t a_offset) { (*static_cast<decltype(addConstants)*>(a_add))(a_bytes, a_offset); }, &addConstants);
			if (a_depthOnly)
				Extensions::LatchSceneResources(a_resources.scene->sceneResources, [](void* a_add, const std::shared_ptr<org::Buffer>& a_buffer, const Versioned& a_versioned, std::size_t a_bytes) { (*static_cast<decltype(add)*>(a_add))(a_versioned ? a_versioned->Key() : a_buffer.get(), a_bytes, 0); }, &add);
			add(a_resources.count.get(), a_depthOnly ? sizeof(kZeroCounts) : kColourCountWords * sizeof(std::uint32_t), 0);
			if (a_depthOnly)
				add(a_resources.retestDispatch.get(), sizeof(kRetestDispatchReset), 0);
			if (!a_depthOnly) {
				if (a_resources.plainCounts)
					add(a_resources.plainCounts->Key(), std::size_t(a_plainWords) * sizeof(std::uint32_t), 0);
			}
			if (a_depthOnly && a_resources.pool && a_buckets)
				for (const auto& counts : a_resources.zBucketCounts)
					if (counts)
						add(counts->Key(), std::size_t(a_buckets) * sizeof(std::uint32_t), 0);
			return out;
		}

		std::size_t LatchedBytes(const std::vector<LatchedCopy>& a_copies)
		{
			return a_copies.empty() ? 0 : std::size_t(a_copies.back().latchOffset) + a_copies.back().bytes;
		}

		/** @brief Packed from a_at. Must follow CommitView's order. */
		std::vector<LatchedCopy> ViewFrameLatched(const void* a_key, const std::vector<FrameBuffer>* a_frameBuffers, const FrameBlockSizes& a_depth, std::uint32_t a_at,
			std::uint32_t a_records)
		{
			std::vector<LatchedCopy> out;
			std::size_t used = 0;
			auto addTo = [&](const void* a_target, std::size_t a_bytes, std::uint64_t a_offset) {
				if (!a_bytes)
					return;
				const std::size_t at = (used + 15) & ~std::size_t(15);
				out.push_back({ a_target, static_cast<std::uint32_t>(a_at + at), static_cast<std::uint32_t>(a_bytes), a_offset });
				used = at + a_bytes;
			};
			auto add = [&](std::size_t a_bytes, std::uint64_t a_offset) { addTo(a_key, a_bytes, a_offset); };
			for (const auto& frameBuffer : a_frameBuffers ? std::span<const FrameBuffer>(*a_frameBuffers) : std::span<const FrameBuffer>())
				if (frameBuffer.copy)
					addTo(frameBuffer.copy.get(), std::size_t(frameBuffer.elements) * frameBuffer.stride, 0);
			add(sizeof(DrawBindings) * a_records, std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes);
			add(a_depth.ps[kSharedDataRegister], FrameSlotOffset(true, kSharedDataRegister));
			add(a_depth.ps[kFeatureDataRegister], FrameSlotOffset(true, kFeatureDataRegister));
			FrameRowWrites([](void* a_add, std::size_t a_bytes, std::uint64_t a_offset) { (*static_cast<decltype(add)*>(a_add))(a_bytes, a_offset); }, &add);
			return out;
		}

		void RequireLatchedBlock(GrowthBuild& a_build, LatchHandle a_latch, const std::vector<LatchedCopy>& a_copies)
		{
			if (const std::size_t bytes = LatchedBytes(a_copies))
				SceneBufferSet::Require(a_build, a_latch, static_cast<std::uint32_t>(bytes), 0);
		}
	}

	namespace
	{
		/** @brief Only what the requirements and shapes read. A material write moves the versions and generations, but no shape. */
		std::uint64_t LookupsWitness(const Lookups& a_lookups, const SceneTables& a_tables)
		{
			std::uint64_t hash = Util::Fnv1a::kOffset;
			const std::size_t slots = a_lookups.pipelines.size(), tabled = a_tables.pipelines.size();
			MixWitness(hash, a_lookups.instance);
			MixWitness(hash, slots);
			MixWitness(hash, tabled);
			for (std::size_t p = 0; p < slots; ++p) {
				const auto& entry = a_lookups.pipelines[p];
				const bool keyed = p < tabled && entry.key == a_tables.pipelines[p];
				MixWitness(hash, (std::uint64_t(entry.setIndex) << 1) | (keyed ? 1u : 0u));
				if (p < tabled)
					MixWitness(hash, a_tables.pipelines[p].rasterFlags);
			}
			MixWitness(hash, a_lookups.shadowSlotKeys.size());
			return hash;
		}

		/** @brief The map rows of every mode and rasterizer state pair the shadow layouts draw. */
		std::uint64_t ShadowRowsWitness(const Lookups& a_lookups, const std::vector<ShadowViewLayout>& a_placements, const std::vector<ShadowViewLayout>& a_occlusion)
		{
			std::uint64_t hash = Util::Fnv1a::kOffset;
			std::array<std::uint64_t, 16> seen{};
			std::size_t pairs = 0;
			const auto rows = [&](const std::vector<ShadowViewLayout>& a_layouts) {
				for (const auto& view : a_layouts) {
					const std::uint64_t pair = (std::uint64_t(view.modeIndex) << 32) | view.rasterState;
					if (std::find(seen.begin(), seen.begin() + pairs, pair) != seen.begin() + pairs)
						continue;
					if (pairs < seen.size())
						seen[pairs++] = pair;
					const auto row = a_lookups.ShadowMapRow(view.modeIndex, view.rasterState);
					MixWitness(hash, pair);
					MixWitness(hash, row.size());
					for (const std::uint32_t pipeline : row)
						MixWitness(hash, pipeline);
				}
			};
			rows(a_placements);
			rows(a_occlusion);
			return hash;
		}

		/** @brief Exactly what the requirement pass reads. Anything more it reads must be added here, or a stale revision is kept. */
		std::uint64_t TablesWitness(const SceneTables& a_tables, const Draws::DrawBoundStore& a_bound)
		{
			std::uint64_t hash = Util::Fnv1a::kOffset;
			MixWitness(hash, a_tables.objects.size());
			MixWitness(hash, a_tables.materials.size());
			MixWitness(hash, a_bound.draws);
			MixWitness(hash, a_bound.shadowVersion);
			MixWitness(hash, a_bound.perPipeline.size());
			for (const std::uint64_t draws : a_bound.perPipeline)
				MixWitness(hash, draws);
			MixWitness(hash, a_tables.pipelines.size());
			for (const auto& key : a_tables.pipelines) {
				MixWitness(hash, (std::uint64_t(key.vertexDescriptor) << 32) | key.pixelDescriptor);
				MixWitness(hash, (std::uint64_t(key.rasterFlags) << 32) | key.passDescriptor);
				MixWitness(hash, key.vertexLayout);
			}
			MixWitness(hash, a_tables.ShadowKeyCount());
			MixWitness(hash, a_tables.usedPipelineBits.size());
			for (const std::uint64_t word : a_tables.usedPipelineBits)
				MixWitness(hash, word);
			for (const std::uint32_t count : a_tables.rangeCount)
				MixWitness(hash, count);
			MixWitness(hash, a_tables.geometries.size());
			MixWitness(hash, a_tables.geometryShapes);
			MixWitness(hash, a_tables.families.RequirementsWitness());
			MixWitness(hash, a_tables.streamRows.size());
			for (const auto& row : a_tables.streamRows)
				MixWitness(hash, row.object != Api::VertexStreamRow::kNoObject ? (std::uint64_t(row.first) << 32) | row.count : ~std::uint64_t{ 0 });
			return hash;
		}

		/** @brief Fills a_key, and says whether it differs from the last sealed revision's or there is none to keep. */
		bool RequirementsMoved(ImplProducer& a_producer, const ImplSnapshotBuilder::RevisionReuse& a_reuse, const ScenePublication& a_publication,
			const Lookups& a_lookups, ImplSnapshotBuilder::RevisionReuse::Key& a_key)
		{
			DCLF_ZONE("CS.DCLF.MakeRevisionShapes.Key");
			const auto& tables = *a_publication.tables;
			const auto& producer = a_producer.producer;
			const auto& inputs = producer.inputs;
			Draws::UpdateDrawBound(a_producer.producer.drawBound, tables, a_publication.tablesGeneration);
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::StoreUpdated<Draws::DrawBoundStore>{ producer.drawBound, tables, producer.frame });
			a_key = { TablesWitness(tables, producer.drawBound), a_publication.catalog, a_publication.tablesGeneration, inputs.generation,
				LookupsWitness(a_lookups, tables), ShadowRowsWitness(a_lookups, inputs.shadowPlacements, producer.occlusionLayouts),
				VolatileInputs(inputs) };
			return !a_reuse.valid || !(a_reuse.key == a_key);
		}
	}

	std::uint64_t Draws::VolatileInputs(const RevisionInputs& a_inputs)
	{
		std::uint64_t hash = Util::Fnv1a::kOffset;
		const auto targets = [&hash](const auto& a_latched) {
			const auto keys = a_latched.load(std::memory_order_acquire);
			MixWitness(hash, keys ? keys->size() + 1 : 0);
			if (keys)
				for (const void* key : *keys)
					MixWitness(hash, reinterpret_cast<std::uintptr_t>(key));
		};
		if (const auto& s = a_inputs.scene) {
			MixWitness(hash, s->visibilityEvents && s->visibilityReadback ? s->visibilityReadback->list->Wanted() : 0u);
			MixWitness(hash, s->pool ? s->pool->fragmentedAt.load(std::memory_order_relaxed) : 0u);
			MixWitness(hash, s->foliage ? s->foliage->demand->Groups() : 0u);
		}
		if (a_inputs.main)
			targets(a_inputs.main->latchedTargets);
		if (a_inputs.shadow)
			targets(a_inputs.shadow->latchedTargets);
		for (const auto& view : a_inputs.views) {
			const auto frameBuffers = view.resources ? view.resources->frameBuffers.Load() : nullptr;
			MixWitness(hash, frameBuffers ? frameBuffers->size() + 1 : 0);
			if (!frameBuffers)
				continue;
			for (const auto& frameBuffer : *frameBuffers) {
				MixWitness(hash, reinterpret_cast<std::uintptr_t>(frameBuffer.copy.get()));
				MixWitness(hash, (std::uint64_t(frameBuffer.elements) << 32) | frameBuffer.stride);
			}
		}
		return hash;
	}

	void IndirectDraws::Impl::EnsureRevisionLatches()
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		auto& latches = producer.latches;
		auto& handles = producer.latchHandles;
		const auto& inputs = producer.inputs;
		// The seals make the actual blocks.
		if (!handles) {
			auto& buffers = SceneBufferSet::Get();
			const auto perRun = SceneBufferSet::LatchRegions::PerRun;
			const auto shared = SceneBufferSet::LatchRegions::Shared;
			// Headroom, because a commit's frame blocks change size.
			const auto latched = org::services::GrowthPolicy::Headroom(100, 4096);
			// The commits write the bucket maps, tables and class regions only when the copy's region holds another shape's (LatchRegionsHeld),
			// so these latches keep their values between submissions.
			const auto keep = SceneBufferSet::Unwritten::Keep;
			const auto exact = org::services::GrowthPolicy::Headroom(0);
			handles.main = buffers.RegisterLatch("cs.dclf.latch", perRun, exact, keep);
			// Each commit writes or zeroes every copy (LatchedUploads::Finish), so these read zeros where nothing was written.
			for (auto& block : handles.mainLatched)
				block = buffers.RegisterLatch("cs.dclf.latched-copies", perRun, latched);
			handles.shadow = buffers.RegisterLatch("cs.dclf.shadow.latch", perRun, exact, keep);
			handles.shadowZeros = buffers.RegisterLatch("cs.dclf.shadow.zeros", shared);
			handles.shadowLatched = buffers.RegisterLatch("cs.dclf.latched-copies", perRun, latched);
			for (const auto& slot : ViewSlots()) {
				if (!Extensions::ViewRegistered(slot.view))
					continue;
				const std::size_t v = ViewIndex(slot.view);
				handles.views[v] = buffers.RegisterLatch(fmt::format("{}.latch", TraitsOf(slot.view).prefix), perRun, exact, keep);
				handles.viewZeros[v] = buffers.RegisterLatch(fmt::format("{}.zeros", TraitsOf(slot.view).prefix), shared);
			}
		}
		if (!latches.shadowLaidOut && inputs.shadow) {
			latches.shadow = InitialShadowLatchLayout();
			latches.shadowLaidOut = true;
		}
		for (const auto& slot : ViewSlots())
			if (const std::size_t v = ViewIndex(slot.view); !latches.viewsLaidOut[v] && inputs.views[v].resources) {
				latches.views[v] = ViewLatchLayout::Initial(TraitsOf(slot.view));
				latches.viewsLaidOut[v] = true;
			}
	}

	bool IndirectDraws::Impl::MakeRevision(const ScenePublication& a_publication, std::uint32_t a_frame)
	{
		DCLF_ZONE("CS.DCLF.MakeRevisionShapes");
		auto& reuse = revisionReuse;
		revisions.waitsFor = "the builds of a newer build state";
		revisionInputsSlot.TakeInto(producer.inputs);
		producer.frame = a_frame;
		auto& buffers = SceneBufferSet::Get();
		buffers.SetUploads(producer.inputs.uploads);
		const auto& inputs = producer.inputs;
		auto* host = RenderGraphRuntime::Get().Host();
		// Until every build of the newer state is staged, recordings would be of the old graphs. SettleBuildState then posts inputs again.
		if (inputs.build && inputs.build->serial > BuiltBuildSerial())
			return false;
		if (!inputs.main || !inputs.main->scene || !host || !a_publication.tables) {
			reuse.valid = false;
			return false;
		}
		const auto& tables = *a_publication.tables;
		// Never the frame's installed lookups and catalog, which may be older than the tables.
		static const Lookups kNoLookups;
		const Lookups& lookups = a_publication.lookups ? *a_publication.lookups : kNoLookups;
		const PipelineCatalog* catalog = a_publication.catalog.get();
		EnsureRevisionLatches();
		ImplSnapshotBuilder::RevisionReuse::Key key;
		const bool moved = RequirementsMoved(*this, reuse, a_publication, lookups, key);
		// Two things change the seal without moving the key: a shrink whose smaller version is ready, and a buffer move, whose new addresses
		// frames wait for (SceneBufferSet::AddressesCurrent).
		if (!moved && !SceneBufferSet::Get().ShrinkPending() && !SceneBufferSet::Get().AddressesMoved())
			return true;
		reuse.valid = false;
		const auto assemble = [&] {
			DCLF_ZONE("CS.DCLF.MakeRevisionShapes.Assemble");
			if (!AssembleRevision(a_frame))
				return false;
			reuse.key = std::move(key);
			reuse.valid = true;
			return true;
		};
		RevisionMake make{ *this, a_publication, tables, lookups, catalog };
		make.lookupsWitness = key.lookups;
		auto build = buffers.Begin();
		{
			DCLF_ZONE("CS.DCLF.MakeRevisionShapes.Require");
			for (auto* participant : participants)
				participant->RequireSequences(make, build);
			for (auto* participant : participants)
				participant->RequireLatched(make, build);
			RequireLatches(build);
		}
		// No seal means a growth is in flight, whose completion wakes the builder.
		auto seal = [&] {
			DCLF_ZONE("CS.DCLF.MakeRevisionShapes.Seal");
			return buffers.Seal(std::move(build));
		}();
		if (!seal) {
			revisions.waitsFor = "a buffer growth";
			return false;
		}
		const auto& sealed = *seal.named;
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MainVersionsSealed{ *inputs.main, sealed });
		// Must run before any shape is made from the set.
		if (const auto& s = inputs.scene) {
			Extensions::SealSceneResources(sealed, s->sceneResources);
			if (s->visibilityEvents && s->visibilityReadback)
				s->visibilityReadback->list->Grow(static_cast<std::uint32_t>(sealed.Of(s->visibilityEvents).units));
		}
		if (!revisions.layout || !(*revisions.layout == producer.mainLayout))
			revisions.layout = std::make_shared<const MainLayout>(producer.mainLayout);
		revisions.sealed = std::move(seal);
		const MainLayout& mainLayout = *revisions.layout;
		// Without a moved shapes key the new revision keeps the last shapes.
		for (auto* participant : participants)
			participant->NoteSealed(make);
		const auto shapesKey = [&] {
			DCLF_ZONE("CS.DCLF.MakeRevisionShapes.ShapesKey");
			return RevisionShapesKey(sealed, make);
		}();
		if (shapesKey == revisionShapesKey) {
			return assemble();
		}
		revisionShapesKey = shapesKey;
		{
			DCLF_ZONE("CS.DCLF.MakeRevisionShapes.Shapes");
			for (auto* participant : participants)
				participant->MakeShapes(make, sealed, mainLayout);
		}
		return assemble();
	}

	void IndirectDraws::Impl::RequireRevisionSet(RevisionMake& a_make, GrowthBuild& a_build)
	{
		const auto& tables = a_make.tables;
		const auto& inputs = producer.inputs;
		auto& r = *inputs.main;
		const auto& latches = producer.latches;
		if (inputs.scene)
			RequireSceneTables(a_build, *inputs.scene, tables);
		// RequireMain lays out a bucket per set index.
		a_make.indirect = a_make.catalog ? GetIndirectState(*a_make.catalog) : IndirectState{};
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d)
			a_make.familyOn[d] = CatalogFamilyPipelines(a_make.catalog, static_cast<Api::DrawFamily>(d), a_make.familyPipelines[d]);
		RequireMain(a_build, r, a_make);
		if (inputs.scene)
			RequireIndexPool(a_build, *inputs.scene, tables, a_make.publication.tablesGeneration);
		// Here rather than in a colour commit, since a frame without claims runs none. The bucket map covers every pipeline slot, since a
		// commit draws nothing for slots past it.
		{
			const std::uint32_t views = inputs.shadowCandidates;
			const auto& layout = latches.main;
			ReserveMainLatch(std::max(views, layout.cascades), std::max(views, layout.shadowVolumes), std::max(layout.buckets, static_cast<std::uint32_t>(tables.pipelines.size())));
		}
	}

	void IndirectDraws::Impl::RequireRevisionViews(RevisionMake& a_make, GrowthBuild& a_build)
	{
		const auto& tables = a_make.tables;
		const auto& inputs = producer.inputs;
		auto& viewOn = a_make.viewOn;
		for (const auto& slot : ViewSlots()) {
			const auto kind = slot.view;
			if (!Extensions::ViewRegistered(kind))
				continue;
			const std::size_t v = ViewIndex(kind);
			const auto& traits = TraitsOf(kind);
			const auto& view = inputs.views[v];
			viewOn[v] = view.targets.colour != DXGI_FORMAT_UNKNOWN;
			ViewPipelinesOf(kind, a_make.catalog, tables, view.targets, viewOn[v], view.techniquesLeftOut, viewRevisionPipelines[v]);
			if (traits.OverMainView())
				ViewForwardSlotsOf(tables, viewOn[v] && producer.inputs.cpuPipeline, viewForwardSlots);
			for (std::size_t d = 0; traits.trees && d < Extensions::kDrawFamilies; ++d) {
				const auto family = static_cast<Api::DrawFamily>(d);
				viewRevisionFaces[v][d] = viewOn[v] && Extensions::DrawFamilyHasFaces(family) ?
				                              ForwardPipelineOf(a_make.catalog, ForwardPipelineKey{ 0, 0, DrawFamilyLaneSlotOf(family).forwardFlags }, view.targets) :
				                              rhi::PipelineHandle{};
			}
			if (!view.resources || (traits.OverMainView() && !viewOn[v]))
				continue;
			// Grown a page at a time.
			if (OwnsFrameConstants(traits) && view.resources->frameConstants && producer.latches.viewsLaidOut[v]) {
				const auto frameBuffers = view.resources->frameBuffers.Load();
				const auto bytes = static_cast<std::uint32_t>(LatchedBytes(ViewFrameLatched(view.resources->frameConstants.get(), frameBuffers.get(), inputs.blockSizes[kDepthShape], 0, traits.faces)));
				if (auto& layout = producer.latches.views[v]; bytes > layout.frameBytes)
					layout.frameBytes = (bytes + 4095u) & ~4095u;
			}
			// Its shape is made from the same plan, so the shape never indexes past its buffers.
			auto& plan = a_make.viewPlans[v];
			PlanViewBuckets(traits, producer.mainLayout, a_make.lookups, a_make.indirect, viewRevisionPipelines[v], traits.OverMainView() ? std::span<const std::uint8_t>(viewForwardSlots) : std::span<const std::uint8_t>{}, plan);
			RequireView(a_build, *view.resources, static_cast<std::uint32_t>(std::max<std::size_t>(plan.map.size(), tables.pipelines.size())),
				static_cast<std::uint32_t>(plan.buckets.size()), plan.draws);
		}
	}

	void IndirectDraws::Impl::RequireRevisionLatched(RevisionMake& a_make, GrowthBuild& a_build)
	{
		const auto& inputs = producer.inputs;
		auto& r = *inputs.main;
		auto& zPlans = a_make.zPlans;
		auto& mainLatched = a_make.mainLatched;
		for (const std::size_t shape : { kDepthShape, kColourShape }) {
			if (!inputs.mainKnown[shape] || !a_make.indirect.valid)
				continue;
			const bool depthOnly = shape == kDepthShape;
			if (depthOnly && r.pool)
				PlanZBuckets(producer.mainLayout, a_make.lookups, a_make.tables, a_make.indirect, zPlans[shape]);
			const std::uint32_t plainWords = depthOnly ? 0u : a_make.plainPlan->Words();
			mainLatched[shape] = MainLatchedLayout(r, depthOnly, inputs.blockSizes[shape], static_cast<std::uint32_t>(zPlans[shape].calls.size()), plainWords);
			RequireLatchedBlock(a_build, producer.latchHandles.mainLatched[shape], mainLatched[shape]);
		}
	}

	void IndirectDraws::Impl::MakeMainShapes(RevisionMake& a_make, const NamedVersions& a_sealed, const MainLayout& a_layout)
	{
		const auto& inputs = producer.inputs;
		const auto& handles = producer.latchHandles;
		std::array<std::shared_ptr<const FamilyPipelines>, Extensions::kDrawFamilies> families{};
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d)
			if (a_make.familyOn[d])
				families[d] = std::make_shared<const FamilyPipelines>(a_make.familyPipelines[d]);
		for (const std::size_t shape : { kDepthShape, kColourShape }) {
			auto& mainShape = producer.made.main[shape];
			mainShape = nullptr;
			// No commit has captured this segment's viewport and frame blocks yet.
			if (!inputs.mainKnown[shape] || !a_make.indirect.valid)
				continue;
			auto frame = std::make_shared<PassFrame>();
			frame->sequenceDraws = a_layout.sequenceDraws;
			frame->sequenceDecals = a_layout.sequenceDecals;
			// From slot capacities, not the tables: a later publication under the same revision may hold more draws than these. The depth segment
			// uses plain bucketed draws instead.
			if (shape == kColourShape) {
				frame->plainPlan = a_make.plainPlan;
				frame->terrainCapacity = a_layout.terrainCapacity;
				frame->forwardCapacity = a_layout.forwardCapacity;
				frame->refractionCapacity = a_layout.refractionCapacity;
			}
			const auto& viewport = inputs.viewport[shape];
			frame->width = viewport.width;
			frame->height = viewport.height;
			frame->minDepth = viewport.minDepth;
			frame->maxDepth = viewport.maxDepth;
			frame->resourceHeap = inputs.resourceHeap;
			frame->samplerHeap = inputs.samplerHeap;
			frame->indirect = a_make.indirect;
			frame->families = families;
			frame->latch = a_sealed.Latch(handles.main);
			frame->latchLayout = producer.latches.main;
			frame->zPlan = std::make_shared<const ZBucketPlan>(std::move(a_make.zPlans[shape]));
			frame->latched.copies = std::move(a_make.mainLatched[shape]);
			if (!frame->latched.copies.empty())
				frame->latched.latch = a_sealed.Latch(handles.mainLatched[shape]);
			mainShape = std::move(frame);
		}
	}

	void IndirectDraws::Impl::MakeViewShapes(RevisionMake& a_make, const NamedVersions& a_sealed)
	{
		const auto& inputs = producer.inputs;
		auto& r = *inputs.main;
		const auto& handles = producer.latchHandles;
		const auto& latches = producer.latches;
		const auto& indirect = a_make.indirect;
		const auto& viewOn = a_make.viewOn;
		// A family's face lists form one unit group, so the smallest counts.
		std::array<std::uint32_t, Extensions::kDrawFamilies> familyUnits{};
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
			const auto family = static_cast<Api::DrawFamily>(d);
			const auto& faces = Extensions::DrawFamilyOf(family).faces;
			if (const auto& s = inputs.scene; s && faces.lists && FamilySetUp(*s, family)) {
				UnitGroup units;
				Api::DrawFamilyLists lists{ *s, {}, &units };
				faces.lists(lists);
				for (const auto& view : inputs.views)
					if (view.resources)
						for (const auto& list : view.resources->faceLists[d])
							units.Add(list);
				familyUnits[d] = static_cast<std::uint32_t>(std::min<std::uint64_t>(units.Units(a_sealed), UINT32_MAX));
			}
		}
		for (const auto& slot : ViewSlots()) {
			const std::size_t v = ViewIndex(slot.view);
			const auto& traits = TraitsOf(slot.view);
			const auto& view = inputs.views[v];
			auto& shape = producer.made.views[v];
			shape = nullptr;
			ViewLatches viewLatches;
			if (latches.viewsLaidOut[v])
				viewLatches = { a_sealed.Latch(handles.views[v]), a_sealed.Latch(handles.viewZeros[v]), latches.views[v] };
			const bool ready = traits.OverMainView() ? viewOn[v] && inputs.mainKnown[kColourShape] && viewLatches.latch : inputs.scene != nullptr;
			if (!view.resources || !indirect.valid || !ready)
				continue;
			ViewShapeInputs in;
			in.plan = std::move(a_make.viewPlans[v]);
			in.resourceHeap = inputs.resourceHeap;
			in.samplerHeap = inputs.samplerHeap;
			in.indirect = indirect;
			in.latches = &viewLatches;
			const auto& own = view.resources->frameConstants;
			in.frameConstantsAddress = own ? view.resources->frameConstantsAddress : r.frameConstantsAddress;
			in.frameConstantsRef = own ? view.resources->frameConstantsRef : r.frameConstantsRef;
			in.frameBlocks = view.resources->frameBlocks;
			if (own && viewLatches.latch && viewLatches.layout.frameBytes) {
				const auto frameBuffers = view.resources->frameBuffers.Load();
				in.frameCopies = ViewFrameLatched(own.get(), frameBuffers.get(), inputs.blockSizes[kDepthShape], viewLatches.layout.FrameOffset(), traits.faces);
				if (LatchedBytes(in.frameCopies) > viewLatches.layout.Bytes())
					in.frameCopies.clear();  // laid out for smaller blocks, so the commit stages them
			}
			in.width = view.width;
			in.height = view.height;
			in.depthRange = view.depthRange;
			in.sequenceDraws = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_sealed.Of(view.resources->sequences).units, UINT32_MAX));
			for (std::size_t d = 0; traits.trees && d < Extensions::kDrawFamilies; ++d)
				if (viewRevisionFaces[v][d].valid() && a_make.familyOn[d] && familyUnits[d])
					in.faces[d] = { viewRevisionFaces[v][d], a_make.familyPipelines[d].drawSignature, familyUnits[d] };
			if (!traits.OverMainView() || ((!in.plan.buckets.empty() || in.plan.forward) && viewLatches.zeros))
				shape = MakeViewShape(*view.resources, in);
		}
	}

	std::uint64_t IndirectDraws::Impl::RevisionShapesKey(const NamedVersions& a_sealed, const RevisionMake& a_make) const
	{
		ShapesKeyMixer mixer;
		auto mix = [&mixer](std::uint64_t a_value) { mixer.Mix(a_value); };
		// Everything a shape reads must be mixed in, or a stale shape is kept.
		const auto& inputs = producer.inputs;
		const auto& lookups = a_make.lookups;
		// Moves when a version or latch block is replaced.
		mix(a_sealed.Serial());
		if (const auto& layout = revisions.layout) {
			mix(layout->zBucketsLayout);
			mix(layout->slotsLayout);
			mixer.Raw(std::array<std::uint32_t, 7>{ layout->sequenceDraws, layout->sequenceDecals, layout->decalRanges, layout->terrainCapacity[0], layout->terrainCapacity[1],
				layout->forwardCapacity, layout->refractionCapacity });
		}
		mix(inputs.resourceHeap.index);
		mix(inputs.resourceHeap.generation);
		mix(inputs.samplerHeap.index);
		mix(inputs.samplerHeap.generation);
		mix(a_make.lookupsWitness);
		mix(ShadowRowsWitness(lookups, inputs.shadowPlacements, producer.occlusionLayouts));
		mix(a_make.tables.pipelines.size());
		// No shadow input carries the SharedData and FeatureData sizes.
		if (inputs.shadow) {
			const auto blocks = ShadowArenaBlocksOf();
			mix((std::uint64_t(blocks.sharedBytes) << 32) | blocks.featureBytes);
		}
		for (const auto* participant : participants)
			participant->MixShapesKey(a_make, mixer);
		return mixer.key;
	}

	void IndirectDraws::Impl::MixMainShapesKey(const RevisionMake& a_make, ShapesKeyMixer& a_mixer) const
	{
		const auto& inputs = producer.inputs;
		a_mixer.Fields(a_make.indirect);
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
			a_mixer.Mix(a_make.familyOn[d] ? 1u : 0u);
			if (a_make.familyOn[d])
				a_mixer.Raw(a_make.familyPipelines[d]);
		}
		const auto& r = *inputs.main;
		a_mixer.Ptr(&r);
		a_mixer.Raw(producer.latches.main);
		a_mixer.Ptr(r.latchedTargets.load(std::memory_order_acquire).get());
		a_mixer.Ptr(r.pool.get());
		for (const std::size_t shape : { kDepthShape, kColourShape }) {
			a_mixer.Mix(inputs.mainKnown[shape]);
			a_mixer.Raw(inputs.viewport[shape]);
			a_mixer.Raw(inputs.blockSizes[shape]);
		}
	}

	void IndirectDraws::Impl::MixViewShapesKey(ShapesKeyMixer& a_mixer) const
	{
		const auto& inputs = producer.inputs;
		const auto& latches = producer.latches;
		for (const auto& slot : ViewSlots()) {
			const auto kind = slot.view;
			const std::size_t v = ViewIndex(kind);
			const auto& view = inputs.views[v];
			a_mixer.Ptr(view.resources.get());
			if (!view.resources)
				continue;
			// Named by the view's latched copies, and remade when the main frame buffers change shape.
			if (const auto frameBuffers = view.resources->frameBuffers.Load())
				a_mixer.Ptr(frameBuffers.get());
			a_mixer.Mix(latches.viewsLaidOut[v]);
			a_mixer.Raw(latches.views[v]);
			a_mixer.Raw(view.targets);
			a_mixer.Mix(view.width);
			a_mixer.Mix(view.height);
			a_mixer.Raw(view.depthRange);
			for (const auto& pipeline : viewRevisionPipelines[v]) {
				a_mixer.Mix(pipeline.index);
				a_mixer.Mix(pipeline.generation);
			}
			if (TraitsOf(kind).OverMainView())
				for (const std::uint8_t forward : viewForwardSlots)
					a_mixer.Mix(forward);
			if (TraitsOf(kind).trees)
				for (const auto& pipeline : viewRevisionFaces[v]) {
					a_mixer.Mix(pipeline.index);
					a_mixer.Mix(pipeline.generation);
				}
		}
		// The families' pipelines are in the main part.
		for (std::size_t d = 0; inputs.scene && d < Extensions::kDrawFamilies; ++d)
			if (const auto family = static_cast<Api::DrawFamily>(d); Extensions::DrawFamilyHasFaces(family))
				a_mixer.Mix(FamilySetUp(*inputs.scene, family) ? 1u : 0u);
	}
}
