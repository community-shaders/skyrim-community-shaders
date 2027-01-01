#pragma once

// Shared by the forward-only view batch build and the incremental scene lists. Builder thread, or a pool thread for a compaction.

#include "RenderGraph/BufferRefs.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Render/Direct/IndexContents.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <ORGModuleServices/Async/InboxQueue.h>
#include <ORGModuleServices/VersionedBufferBuild.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Resources/Buffers/Buffer.h>

#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace SceneRenderer::Draws::detail
{
	using Direct::ViewType;
	constexpr std::size_t View(ViewType a_view) { return static_cast<std::size_t>(a_view); }
	constexpr std::uint32_t kNoKey = ~0u;
	constexpr std::uint32_t kIndexFormatR16 = 57;  // DXGI_FORMAT_R16_UINT

	/** @brief One lane before its batch is laid out. It sorts by k0, then k1, then object. */
	struct Lane
	{
		std::uint32_t k0 = 0, k1 = 0;
		std::uint32_t object = 0, sequence = 0;
		std::uint16_t sequenceCount = 0;
		std::uint32_t bucketKey = 0, pipelineSlot = ~0u;
		std::uint32_t flags = 0, fadeRoot = 0;
		float fadeDistance = 0.0f;
		std::uint32_t ranges = 0;      // DrawInput::ranges
		std::uint32_t decalGroup = 0;  // 1 to 3, decal list only
	};
	/** @brief A run of resident sequences. */
	struct Run
	{
		std::uint32_t first = kNoKey;
		std::uint16_t count = 0;
	};
	/** @brief An input's runs per view class, made when it first appears in one. */
	struct InputRuns
	{
		Run main, caster;
		std::array<Run, kOcclusionViews> occlusion{};
	};

	/** @brief Builder scratch, kept warm across sets. */
	struct Scratch
	{
		std::array<std::vector<Lane>, Direct::kViewTypes> lanes;
		std::size_t lastSequences = 0;  // used to reserve the next set
	};
	inline Scratch& BuilderScratch()
	{
		static Scratch scratch;
		return scratch;
	}

	/** @brief Recycled batch storage, which avoids page faults on fresh blocks. Blocks can come back on any thread. Never destroyed. */
	class StoragePool
	{
	public:
		static StoragePool& Get()
		{
			static auto* pool = new StoragePool;
			return *pool;
		}
		/** @brief Builder thread. A block of at least a_bytes, not zeroed. */
		std::shared_ptr<std::byte[]> Take(std::size_t a_bytes)
		{
			Block block;
			while (free.TryPop(block)) {
				kept.fetch_sub(1, std::memory_order_relaxed);
				if (block.size >= a_bytes)
					return Wrap(block);
				delete[] block.bytes;
			}
			const std::size_t size = a_bytes + a_bytes / 4;  // room for growth
			return Wrap({ new std::byte[size], size });
		}

	private:
		struct Block
		{
			std::byte* bytes = nullptr;
			std::size_t size = 0;
		};
		// Frames in flight, plus the installed set and the one being made.
		static constexpr int kKept = 6;
		std::shared_ptr<std::byte[]> Wrap(Block a_block)
		{
			return std::shared_ptr<std::byte[]>(a_block.bytes, [this, size = a_block.size](std::byte* a_bytes) { Give({ a_bytes, size }); });
		}
		void Give(Block a_block)
		{
			if (kept.fetch_add(1, std::memory_order_relaxed) < kKept) {
				free.Push(a_block);
				return;
			}
			kept.fetch_sub(1, std::memory_order_relaxed);
			delete[] a_block.bytes;
		}
		org::async::InboxQueue<Block> free;
		std::atomic<int> kept{ 0 };
	};

	/** @brief Collects one set's resident sequences and the recorder's draw arguments. */
	struct SequenceSink
	{
		std::vector<DrawSequence>& sequences;
		std::vector<Direct::DrawArgs>& args;
		const GeometryDrawsOut& geometries;
		// Index of the first sequence, after those in SceneLists' persistent store.
		std::uint32_t base = 0;
		// When set, takes every geometry slot a walk reads, for SceneLists' reverse map.
		std::vector<std::uint32_t>* walked = nullptr;

		const GeometryDraw* At(std::uint32_t a_index) const
		{
			const std::size_t slots = geometries.SlotCount();
			if (a_index < slots)
				return geometries.slots.At(a_index);
			return a_index - slots < geometries.streamRows.size() ? &geometries.streamRows[a_index - slots] : nullptr;
		}
		/** @brief One plain pulled draw's sequence. The recorder adds the pool's first index. */
		void Emit(const DrawSequence& a_rows, std::uint32_t a_slot, const GeometryDraw& a_geometry, const GeometryDraw* a_stream)
		{
			Emit(a_rows, a_slot, a_geometry, a_stream, 0, a_geometry.indexCount);
		}
		void Emit(const DrawSequence& a_rows, std::uint32_t a_slot, const GeometryDraw& a_geometry, const GeometryDraw* a_stream, std::uint32_t a_begin, std::uint32_t a_end)
		{
			DrawSequence s = a_rows;
			const GeometryDraw& second = a_stream ? *a_stream : a_geometry;
			s.vertexBufferRef = a_geometry.vertexBufferRef;
			s.vertexBufferSize = a_geometry.vertexBufferSize;
			s.vertexStride = a_geometry.vertexStride;
			s.streamBufferRef = second.vertexBufferRef;
			s.streamBufferSize = second.vertexBufferSize;
			s.streamStride = second.vertexStride;
			s.blockPad = 0;
			SetSequenceBlocks(s);
			s.indexBufferAddress = a_geometry.indexBufferAddress;
			s.indexBufferSize = a_geometry.indexBufferSize;
			s.indexFormat = kIndexFormatR16;
			s.indexCount = a_end - a_begin;
			s.instanceCount = 1;
			s.firstIndex = a_geometry.firstIndex + a_begin;
			s.vertexOffset = 0;
			s.firstInstance = 0;
			sequences.push_back(s);
			args.push_back({ s.indexCount, s.firstIndex, a_slot,
				RowsOf(static_cast<std::uint32_t>(s.pipelineRowAddress / kPipelineRowBytes), static_cast<std::uint32_t>(s.materialRowAddress / kMaterialRowBytes)) });
		}
		/** @brief A sequence for each of the input's drawn ranges, or kLodSequences for a LOD skin. Must walk the same way as BuildDrawsCS. */
		Run EmitRanges(const DrawSequence& a_rows, const DrawInput& a_input)
		{
			Run run{ base + static_cast<std::uint32_t>(sequences.size()), 0 };
			const GeometryDraw* stream = a_input.streamIndex != ~0u ? At(a_input.streamIndex) : nullptr;
			const std::uint32_t links = a_input.ranges & kRangeChain ? a_input.ranges & kRangeChainCount : 1u;
			std::uint32_t slot = a_input.geometryIndex;
			for (std::uint32_t link = 0; link < links && slot != kNoNextRange; ++link) {
				const GeometryDraw* geometry = At(slot);
				if (walked)
					walked->push_back(slot);
				if (!geometry)
					break;
				if (a_input.ranges & kRangeLod) {
					const std::array<std::uint32_t, 3> ends{ geometry->lodEnds[0], geometry->lodEnds[1], geometry->indexCount };
					for (const std::uint32_t end : ends)
						Emit(a_rows, slot, *geometry, stream, 0, end);
					for (std::size_t level = 1; level < ends.size(); ++level)
						Emit(a_rows, slot, *geometry, stream, ends[level - 1], ends[level]);
					run.count += Direct::kLodSequences;
				} else {
					Emit(a_rows, slot, *geometry, stream);
					++run.count;
				}
				slot = geometry->nextRange;
			}
			return run;
		}
	};

	/**
	 * @brief Row addresses for a set's sequences: offsets into the payload's row parts, whose bases are pushed per list. The derived blocks
	 * are offsets too, which only the GPU path reads.
	 */
	struct RowBases
	{
		std::uint64_t pipelineRows = 0, materialRows = 0;
		RenderGraph::BufferRef pipelineRowsRef, materialRowsRef, shadowRowsRef;  // the direct draws' bases
		const std::vector<ShadowPipelineKey>* slotKeys = nullptr;

		static std::uint64_t AddressOf(const ScenePayload& a_payload, PayloadPart a_part)
		{
			const auto& version = a_payload.versions[static_cast<std::size_t>(a_part)];
			return version ? version->lease->address : 0;
		}
		/** @brief Not a raw ref, because the payload's readers declare its parts. */
		static RenderGraph::BufferRef RefOf(const ScenePayload& a_payload, PayloadPart a_part)
		{
			const auto& version = a_payload.versions[static_cast<std::size_t>(a_part)];
			auto* host = RenderGraphRuntime::Get().Host();
			return host && version && version->lease->buffer ?
			           RenderGraph::MakeBufferRef(org::host::Device(*host), version->lease->buffer->GetAPIResource().GetHandle(), 0, std::source_location::current()) :
			           RenderGraph::BufferRef{};
		}
		/** @brief A main input's rows. */
		DrawSequence Main(const DrawInput& a_input) const
		{
			DrawSequence s{};
			s.pipelineRowAddress = std::uint64_t(a_input.recordIndex >> kRowPipelineShift) * kPipelineRowBytes;
			s.materialRowAddress = std::uint64_t(a_input.recordIndex & kRowMaterialMask) * kMaterialRowBytes;
			s.objectIndex = a_input.objectIndex & kObjectIndexMask;
			return s;
		}
		/** @brief A shadow input's rows. The slot's vertex layout goes in the pipeline-row words and its technique in the pipeline word. */
		DrawSequence Shadow(const DrawInput& a_input, std::uint32_t a_key) const
		{
			DrawSequence s{};
			if (slotKeys && a_key < slotKeys->size()) {
				const auto& key = (*slotKeys)[a_key];
				s.pipelineIndex = key.technique | kShadowSlotTechniqueKnown;
				s.pipelineRowAddress = key.vertexLayout;
			}
			s.materialRowAddress = std::uint64_t(a_input.shadowRow & kRowMaterialMask) * kConstantAlignment;
			s.objectIndex = a_input.objectIndex & kObjectIndexMask;
			return s;
		}
	};

	inline const GeometryDrawsOut& GeometriesOf(const ViewBatchInputs& a_in) { return a_in.main ? a_in.main->geometryDraws : a_in.shadow->geometries; }

	inline RowBases RowBasesOf(const ViewBatchInputs& a_in)
	{
		RowBases rows;
		rows.pipelineRows = RowBases::AddressOf(*a_in.payload, PayloadPart::PipelineRows);
		rows.materialRows = RowBases::AddressOf(*a_in.payload, PayloadPart::MaterialRows);
		rows.pipelineRowsRef = RowBases::RefOf(*a_in.payload, PayloadPart::PipelineRows);
		rows.materialRowsRef = RowBases::RefOf(*a_in.payload, PayloadPart::MaterialRows);
		rows.shadowRowsRef = RowBases::RefOf(*a_in.payload, PayloadPart::ShadowRows);
		rows.slotKeys = a_in.lookups ? &a_in.lookups->shadowSlotKeys : nullptr;
		return rows;
	}

	/** @brief A new set of a_in, with what holds for every list. */
	inline std::shared_ptr<Direct::ViewBatchSet> NewSet(const ViewBatchInputs& a_in, const RowBases& a_rows)
	{
		auto set = std::make_shared<Direct::ViewBatchSet>();
		set->keep = a_in.keep;
		set->indexContents = Direct::IndexContentsOf(a_in.tables->geometries);  // the tables the payloads were built from
		set->geometrySerial = Direct::IndexContentsSerial(set->indexContents);
		set->pipelineRowsBase = a_rows.pipelineRows;
		set->materialRowsBase = a_rows.materialRows;
		set->pipelineRowsRef = a_rows.pipelineRowsRef;
		set->materialRowsRef = a_rows.materialRowsRef;
		set->shadowRowsRef = a_rows.shadowRowsRef;
		return set;
	}

	/** @brief The main payload's kept inputs, or the shadow one's. */
	inline const KeptView<DrawInput>& RegionOf(const ViewBatchInputs& a_in) { return a_in.main ? a_in.main->resident : a_in.shadow->regionInputs; }

	inline std::uint32_t LaneFlagsOf(const DrawInput& a_input)
	{
		const std::uint32_t f = a_input.flags;
		std::uint32_t out = 0;
		out |= (f & kObjectFadeTest) ? Direct::kLaneFadeTest : 0u;
		out |= (f & kObjectHeightTest) ? Direct::kLaneHeightTest : 0u;
		out |= (f & kObjectSunTest) ? Direct::kLaneSunTest : 0u;
		out |= (f & kObjectForward) ? Direct::kLaneForward : 0u;
		out |= (f & kObjectLandscapeLights) ? Direct::kLaneLandscapeLights : 0u;
		out |= ObjectFocusOnly(f) ? Direct::kLaneFocusOnly : 0u;
		out |= (f & kObjectMapHidden) ? Direct::kLaneMapHidden : 0u;
		const std::uint32_t terrain = ObjectTerrainGroup(f);
		out |= terrain == 1 ? Direct::kLaneTerrainGroup1 : terrain == 2 ? Direct::kLaneTerrainGroup2 :
		                                                                  0u;
		return out;
	}

	/** @brief Visits the scene list in order, the resident region first. */
	template <class F>
	void ForEachInput(const ViewBatchInputs& a_in, F&& a_visit)
	{
		const auto visit = [&](const KeptView<DrawInput>& a_view) {
			for (std::size_t i = 0, n = a_view.Count(); i < n; ++i)
				a_visit(*a_view.At(i));
		};
		if (a_in.main)
			visit(a_in.main->resident);
		else if (a_in.shadow)
			visit(a_in.shadow->regionInputs);
		if (a_in.shadow)
			for (const auto& input : a_in.shadow->inputList)
				a_visit(input);
	}

	/** @brief Builds the lists' lanes from the scene list. Each input's sequences are emitted once per view class. */
	class ListBuilder
	{
	public:
		ListBuilder(const ViewBatchInputs& a_in, const RowBases& a_rows, SequenceSink& a_sink, Scratch& a_scratch) :
			rows(a_rows), sinkTarget(&a_sink), lanes(&a_scratch.lanes), forwardOnly(a_in.forwardOnly), tables(a_in.tables)
		{
			if (a_in.catalog)
				zGroups = ZGroupsOf(*a_in.catalog);
			// A query set has no bits of its own and is refused the CPU pipeline.
			for (std::uint32_t v = 0; v < Api::kMaxViewSets; ++v)
				if (const auto set = Api::ViewSetAt(v); Extensions::ViewInCpuPipeline(set)) {
					setBits[v] = Extensions::ViewEntryOf(set).viewBit;
					setForward[v] = Extensions::ViewEntryOf(set).shape.OverMainView();
				}
		}

		/** @brief Redirect where Add pushes lanes and emits sequences. */
		void Target(std::array<std::vector<Lane>, Direct::kViewTypes>& a_lanes, SequenceSink& a_sink)
		{
			lanes = &a_lanes;
			sinkTarget = &a_sink;
		}
		const std::vector<std::uint32_t>& ZGroups() const { return zGroups; }
		/** @brief Limits a forward-only set's main list to the members of each root with a skinned main member. Call before Add. */
		void FindActorRoots(const ViewBatchInputs& a_in)
		{
			actorRoots.clear();
			if (!forwardOnly)
				return;
			ForEachInput(a_in, [&](const DrawInput& a_input) {
				if ((a_input.flags & kObjectPaletteBlock) && !(a_input.flags & kObjectForward) && (a_input.view.mask & kViewMain) && a_input.fadeRoot != ~0u) {
					if (a_input.fadeRoot >= actorRoots.size())
						actorRoots.resize(std::size_t(a_input.fadeRoot) + 1, 0);
					actorRoots[a_input.fadeRoot] = 1;
				}
			});
		}

		/** @brief Returns a_input's runs. With a_reuse, its sequences already exist and none are emitted. */
		InputRuns Add(const DrawInput& a_input, const InputRuns* a_reuse = nullptr)
		{
			InputRuns out = a_reuse ? *a_reuse : InputRuns{};
			Run& mainRun = out.main;
			Run& casterRun = out.caster;
			auto& occlusionRuns = out.occlusion;
			auto& sink = *sinkTarget;
			const std::uint32_t mask = a_input.view.mask;
			const bool drawable = (a_input.flags & kInputDrawable) != 0;
			const std::uint32_t decalGroup = ObjectDecalGroup(a_input.flags);
			const bool forward = (a_input.flags & kObjectForward) != 0;
			const auto mainRuns = [&]() -> const Run& {
				if (mainRun.first == kNoKey)
					mainRun = sink.EmitRanges(rows.Main(a_input), a_input);
				return mainRun;
			};
			if (forwardOnly) {
				// For the focus marks: the main lanes of every root with a skinned member, an actor's.
				if (drawable && !decalGroup && !forward && (mask & kViewMain) && a_input.fadeRoot < actorRoots.size() && actorRoots[a_input.fadeRoot])
					AddMain(ViewType::Main, a_input, mainRuns(), ZGroupOf(a_input.pipelineIndex), a_input.pipelineIndex);
				if (drawable && forward && (mask & kViewForward) && !(mask & kViewRefraction))
					AddMain(ViewType::Forward, a_input, mainRuns(), 0, a_input.pipelineIndex);
				if (drawable && (mask & kViewRefraction))
					AddMain(ViewType::Refraction, a_input, mainRuns(), 0, 0).bucketKey = 0;
				for (std::uint32_t v = 0; v < Api::kMaxViewSets; ++v)
					if (drawable && forward && setForward[v] && (mask & setBits[v]) && !(mask & kViewRefraction))
						AddMain(Direct::ViewTypeOfSet(Api::ViewSetAt(v)), a_input, mainRuns(), 0, a_input.pipelineIndex);
				return out;
			}
			if (!decalGroup && !forward && (mask & (kViewMain | kViewMainCull))) {
				if (drawable && (mask & kViewMain))
					AddMain(ViewType::Main, a_input, mainRuns(), ZGroupOf(a_input.pipelineIndex), a_input.pipelineIndex);
				else if (mask & kViewMainCull)
					AddCullOnly(a_input);
			}
			if (drawable && decalGroup && (mask & kViewDecal))
				AddMain(ViewType::Decal, a_input, mainRuns(), decalGroup, a_input.decalOrdinal).decalGroup = decalGroup;
			if (drawable && forward && (mask & kViewForward) && !(mask & kViewRefraction))
				AddMain(ViewType::Forward, a_input, mainRuns(), 0, a_input.pipelineIndex);
			if (drawable && (mask & kViewRefraction))
				AddMain(ViewType::Refraction, a_input, mainRuns(), 0, 0).bucketKey = 0;
			for (std::uint32_t v = 0; v < Api::kMaxViewSets; ++v)
				if (drawable && (mask & setBits[v]))
					AddMain(Direct::ViewTypeOfSet(Api::ViewSetAt(v)), a_input, mainRuns(), 0, a_input.pipelineIndex);
			if (drawable && (mask & kViewWater))
				AddMain(ViewType::Water, a_input, mainRuns(), 0, a_input.pipelineIndex);
			const std::uint32_t caster = a_input.view.shadowKey;
			const auto casters = [&]() -> const Run& {
				if (casterRun.first == kNoKey)
					casterRun = sink.EmitRanges(rows.Shadow(a_input, caster), a_input);
				return casterRun;
			};
			if (caster != kNoKey) {
				if (mask & kViewSunCaster)
					AddShadow(ViewType::Sun, a_input, casters(), caster);
				if (mask & kViewSpotCaster)
					AddShadow(ViewType::Spot, a_input, casters(), caster);
				if (mask & kViewPointCaster)
					AddShadow(ViewType::Point, a_input, casters(), caster);
			}
			for (std::uint32_t v = 0; v < kOcclusionViews; ++v) {
				const std::uint32_t key = a_input.view.occlusionKey[v];
				if (key == kNoKey || !(mask & (kViewSkyOccluder << v)))
					continue;
				if (occlusionRuns[v].first == kNoKey)
					occlusionRuns[v] = sink.EmitRanges(rows.Shadow(a_input, key), a_input);
				AddShadow(Direct::OccluderViewType(v), a_input, occlusionRuns[v], key);
			}
			return out;
		}

	private:
		std::uint32_t ZGroupOf(std::uint32_t a_set) const { return a_set < zGroups.size() ? zGroups[a_set] : 0xFFFFFu; }

		Lane& Push(ViewType a_view, const DrawInput& a_input, const Run& a_run)
		{
			auto& lane = (*lanes)[View(a_view)].emplace_back();
			lane.object = a_input.objectIndex & kObjectIndexMask;
			lane.sequence = a_run.first == kNoKey ? 0u : a_run.first;
			lane.sequenceCount = a_run.count;
			lane.flags = LaneFlagsOf(a_input);
			if (a_view == ViewType::Sun)
				lane.flags |= (a_input.sunCasterExclusion << Direct::kLaneSunCasterExclusionShift) & Direct::kLaneSunCasterExclusionMask;
			lane.fadeRoot = a_input.fadeRoot == ~0u ? 0u : a_input.fadeRoot + 1;
			lane.fadeDistance = a_input.fadeDistance;
			lane.ranges = a_input.ranges;
			return lane;
		}
		Lane& AddMain(ViewType a_view, const DrawInput& a_input, const Run& a_run, std::uint32_t a_k0, std::uint32_t a_k1)
		{
			auto& lane = Push(a_view, a_input, a_run);
			lane.k0 = a_k0;
			lane.k1 = a_k1;
			lane.bucketKey = a_input.pipelineIndex;
			lane.pipelineSlot = a_input.recordIndex >> kRowPipelineShift;
			if (tables && lane.pipelineSlot < tables->pipelines.size()) {
				const std::uint32_t raster = tables->pipelines[lane.pipelineSlot].rasterFlags;
				lane.flags |= (raster & kRasterParticleShader) ? Direct::kLaneForwardLast : 0u;
				lane.flags |= RasterRefraction(raster) ? Direct::kLaneRefraction : 0u;
				lane.flags |= RasterRefractionLines(raster) ? Direct::kLaneRefractionLines : 0u;
				lane.flags |= RasterBlockOutHost(raster) ? Direct::kLaneBlockOutHost : 0u;
			}
			return lane;
		}
		// Cull-only: no sequences, sorted after every drawn lane.
		void AddCullOnly(const DrawInput& a_input)
		{
			auto& lane = Push(ViewType::Main, a_input, Run{});
			lane.k0 = 1u << 31;
			lane.flags |= Direct::kLaneCullOnly;
			lane.bucketKey = kNoKey;
		}
		// The view's map row picks the pipeline for its mode and state.
		void AddShadow(ViewType a_view, const DrawInput& a_input, const Run& a_run, std::uint32_t a_key)
		{
			auto& lane = Push(a_view, a_input, a_run);
			lane.k1 = a_key;
			lane.bucketKey = a_key;
		}

		const RowBases& rows;
		SequenceSink* sinkTarget;
		std::array<std::vector<Lane>, Direct::kViewTypes>* lanes;
		bool forwardOnly = false;
		std::vector<std::uint8_t> actorRoots;  // by fade root, forward-only sets only
		std::vector<std::uint32_t> zGroups;
		const SceneTables* tables = nullptr;
		std::array<std::uint32_t, Api::kMaxViewSets> setBits{};
		std::array<bool, Api::kMaxViewSets> setForward{};
	};

	/** @brief The bytes a lane takes in its batch. Must match LayOut's columns. */
	constexpr std::size_t kLaneWords = 15;  // object, sequence, pipelineBucket, flags, fadeRoot, fadeDistance, ranges, 8 live spheres
	constexpr std::size_t kLaneHalves = 1;  // sequenceCount
	constexpr std::size_t kLaneBytes = kLaneWords * 4 + kLaneHalves * 2;

	inline void LayOut(Direct::ViewBatch& a_batch, std::byte* a_base, std::uint32_t a_lanes)
	{
		auto words = reinterpret_cast<std::uint32_t*>(a_base);
		const auto column = [&]() {
			auto* at = words;
			words += a_lanes;
			return at;
		};
		const auto floats = [&]() { return reinterpret_cast<float*>(column()); };
		a_batch.object = column();
		a_batch.sequence = column();
		a_batch.pipelineBucket = column();
		a_batch.flags = column();
		a_batch.fadeRoot = column();
		a_batch.fadeDistance = floats();
		a_batch.ranges = column();
		for (auto& live : a_batch.liveSpheres) {
			live.cx = floats();
			live.cy = floats();
			live.cz = floats();
			live.r = floats();
		}
		auto halves = reinterpret_cast<std::uint16_t*>(words);
		a_batch.sequenceCount = halves;
	}

	/** @brief Known only for a non-moving object whose row matches its geometry. */
	inline bool SnapshotSphere(const SceneTables& a_tables, const Direct::SnapshotSpheres* a_spheres, std::uint32_t a_object, std::array<float, 4>& a_out)
	{
		if (!a_spheres || a_object >= a_spheres->sphere.size() || a_object >= a_tables.objectGeometry.size())
			return false;
		const void* owner = a_spheres->owner[a_object];
		if (!owner || owner != a_tables.objectGeometry[a_object] || a_spheres->moving[a_object])
			return false;
		a_out = a_spheres->sphere[a_object];
		return true;
	}

	/** @brief Lays out a_lanes into a_list's batches, and records the movers. Without a_spheres every lane is a mover. */
	inline void LayOutLanes(const std::vector<Lane>& a_lanes, std::uint32_t a_view, std::uint32_t a_laneCount, std::byte* a_storage, std::uint32_t a_first,
		std::vector<Direct::ViewBatch>& a_list, const SceneTables& a_tables, const Direct::SnapshotSpheres* a_spheres, std::vector<Direct::LaneRef>& a_movers)
	{
		const std::size_t batchBytes = std::size_t(a_laneCount) * kLaneBytes;
		const std::size_t batches = (a_lanes.size() + a_laneCount - 1) / a_laneCount;
		for (std::size_t b = 0; b < batches; ++b) {
			auto& batch = a_list.emplace_back();
			batch.index = a_first + static_cast<std::uint32_t>(b);
			batch.count = static_cast<std::uint32_t>(std::min<std::size_t>(a_laneCount, a_lanes.size() - b * a_laneCount));
			LayOut(batch, a_storage + b * batchBytes, a_laneCount);
			for (std::uint32_t l = 0; l < batch.count; ++l) {
				const auto& lane = a_lanes[b * a_laneCount + l];
				batch.object[l] = lane.object;
				batch.sequence[l] = lane.sequence;
				batch.sequenceCount[l] = lane.sequenceCount;
				batch.pipelineBucket[l] = lane.bucketKey;
				batch.flags[l] = lane.flags;
				batch.fadeRoot[l] = lane.fadeRoot;
				batch.fadeDistance[l] = lane.fadeDistance;
				batch.ranges[l] = lane.ranges;
				std::array<float, 4> sphere{ 0.0f, 0.0f, 0.0f, -1.0f };
				if (!SnapshotSphere(a_tables, a_spheres, lane.object, sphere))
					a_movers.push_back({ static_cast<std::uint16_t>(a_view), batch.index, static_cast<std::uint16_t>(l) });
				for (const auto& live : batch.liveSpheres) {
					live.cx[l] = sphere[0];
					live.cy[l] = sphere[1];
					live.cz[l] = sphere[2];
					live.r[l] = sphere[3];
				}
			}
		}
	}

	/** @brief Sorts a list's lanes and gives them dense buckets. With a_extend, new keys are appended after a base's buckets. */
	inline void SortList(std::vector<Lane>& a_lanes, Direct::ViewBuckets& a_buckets, ankerl::unordered_dense::map<std::uint32_t, std::uint32_t>& a_bucketOf,
		bool a_extend = false)
	{
		std::sort(a_lanes.begin(), a_lanes.end(),
			[](const Lane& a, const Lane& b) { return a.k0 != b.k0 ? a.k0 < b.k0 : a.k1 != b.k1 ? a.k1 < b.k1 :
			                                                                                      a.object < b.object; });
		if (!a_extend)
			a_bucketOf.clear();
		// Lanes of one bucket key are mostly adjacent after the sort.
		std::uint32_t lastKey = kNoKey, lastBucket = 0;
		for (auto& lane : a_lanes) {
			if (lane.bucketKey == kNoKey) {
				lane.bucketKey = 0;  // cull-only, so its bucket is never read
				continue;
			}
			if (lane.bucketKey != lastKey) {
				const auto [it, fresh] = a_bucketOf.try_emplace(lane.bucketKey, static_cast<std::uint32_t>(a_buckets.pipeline.size()));
				if (fresh) {
					a_buckets.pipeline.push_back(lane.bucketKey);
					a_buckets.pipelineSlot.push_back(lane.pipelineSlot);
				}
				lastKey = lane.bucketKey;
				lastBucket = it->second;
			}
			lane.bucketKey = lastBucket;
		}
	}

	/** @brief Writes [first, total) on top of previous, or the whole buffer when it is null. changedSince reports other ranges a backing needs. */
	struct SequencesUpload
	{
		std::shared_ptr<const org::services::PublishedBufferVersion> previous;
		std::uint64_t first = 0, total = 0;
		std::function<void(const std::function<void(const void*, std::size_t, std::uint64_t)>&)> emit;
		std::function<std::optional<std::vector<org::services::BufferByteRange>>(std::uint64_t)> changedSince;
		std::shared_ptr<const void> keep;
	};

	/**
	 * @brief Each set is a shared sorted base, minus tombstoned lanes, plus a delta and a volatile part rebuilt every set. The base is
	 * rebuilt when the delta or dead lanes grow. Builder thread only.
	 */
	class SceneLists
	{
	public:
		SceneLists();
		~SceneLists();
		/** @brief From the last set and the deltas, or by compaction. */
		std::shared_ptr<Direct::ViewBatchSet> Make(const ViewBatchInputs& a_in, const std::shared_ptr<const Direct::SnapshotSpheres>& a_spheres, std::uint64_t a_write,
			SequencesUpload& a_upload);
		/** @brief a_write's version is GPU ready. Null means it failed and the next set compacts. */
		void Posted(std::uint64_t a_write, std::shared_ptr<const org::services::PublishedBufferVersion> a_version);
		/** @brief The next set compacts. */
		void Reset();
		/** @brief Empty when there is nothing to report. Resets the counters. */
		std::string TakeReport();

		struct State;
		struct Compaction;  // runs on the pool

	private:
		std::unique_ptr<State> state;
		std::shared_ptr<Compaction> compaction;
	};
}
