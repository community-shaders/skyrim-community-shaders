// The coordinator's event intake on the scene lane. CollectEvents drains every queue into the pass's batch, ApplyEvents applies
// it with the mirror first, and the retired batch goes back through the retirement chain.

#include "Internal.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "Utils/Zones.h"

#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/ShellState.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"

#include "TextureStreaming/Streamer.h"

#include "RenderGraph/Frame/FrameDriver.h"

namespace SceneRenderer::Scene
{
	namespace
	{
		using ChannelKeys = std::array<std::vector<const void*>, Extensions::kEngineChannelSlots>;

		// A SceneStack channel has no queue, since its events are on the scene's stack.
		void DrainChannels(ChannelKeys& a_keys)
		{
			const auto engineChannels = Extensions::RegisteredEngineChannels();
			for (std::size_t k = 0; k < engineChannels.size(); ++k)
				if (engineChannels[k].kind != Api::ChannelKind::SceneStack) {
					Api::KeySink sink(&a_keys[k]);
					engineChannels[k].drain(sink);
				}
		}


		std::size_t ChannelKeyCount(const ChannelKeys& a_keys)
		{
			std::size_t count = 0;
			for (const auto& keys : a_keys)
				count += keys.size();
			return count;
		}
	}

	struct Coordinator::BatchIndex
	{
		std::vector<SceneTracker::Event*> structural;      // head's attach and detach events, not mirror-only, in order
		std::vector<const SceneCapture::Records*> leaves;  // both heads' captures and leaf updates' records, in order
		bool sawDetach = false;                            // one of structural is a detach
	};

	std::shared_ptr<Coordinator::EventBatch> Coordinator::CollectEvents()
	{
		DCLF_ZONE("CS.DCLF.Scene.CollectEvents");
		// Each queue is drained only to where it stands now, so a pass always ends. The render thread's posts were taken before, so every
		// event older than its capture is in this batch or an earlier one.
		auto& tracker = SceneTracker::Get();
		// During a load the batch applies as usual. Only the pacing differs, one pass a Present and frame start.
		if (channels.loadingSeen.load(std::memory_order_acquire))
			++pumpStats.loading;
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::EventsCollecting{ *this });
		auto batch = std::make_shared<EventBatch>();
		// A throw hands the batch and its engine references to the render thread, never destroys it here.
		BatchUnwindGuard unwindGuard(batch);
		batch->floor = SceneCapture::SequenceFloor();
		batch->heldDetachRounds = SceneTracker::HeldDetachRounds();
		// Only pointer moves here, each queue in push order.
		auto* drained = ChangeOrder::Drain(
			[&] {
				DrainChannels(batch->channelKeys);
				DrainPropertyEvents(batch->properties);
				DrainNodeEvents(batch->nodes);
			},
			[&] { return tracker.Drain(); });
		batch->Append(drained);
		// A detach forces the next category capture, since it can take a category node before the signature sees its cell go.
		std::uint32_t events = 0;
		for (const auto* event = drained; event; event = event->next) {
			++events;
			if (event->stampNs && (!batch->oldestNs || event->stampNs < batch->oldestNs)) {
				batch->oldestNs = event->stampNs;
				batch->oldestFrame = event->stampFrame;
			}
			if (event->mirrorOnly)
				continue;
			if (event->type == SceneTracker::EventType::Detached && !event->unheldExit)
				channels.categoryDetachSeen.store(true, std::memory_order_relaxed);
		}
		events += static_cast<std::uint32_t>(batch->properties.size() + batch->nodes.size() + ChannelKeyCount(batch->channelKeys));
		pumpStats.passEvents.push_back(events);
		return batch;
	}

	void Coordinator::HandBackHeld(std::unique_ptr<MaterialPort::HeldSnapshot>&& a_held)
	{
		if (!a_held || !a_held->reference)
			return;
		MaterialReference reference;
		reference.Adopt(std::exchange(a_held->reference, nullptr));
		EngineReleases::GatherOwner(std::make_shared<MaterialReference>(std::move(reference)));
	}

	void Coordinator::DrainMaterialCaptures()
	{
		auto& s = materialSnapshotStats;
		struct AlphaWritten
		{
			const RE::BSShaderMaterial* material;
			float alpha;
			std::uint64_t sequence;
		};
		std::vector<AlphaWritten> alphaWritten;
		constexpr std::size_t kMaterialAlpha = offsetof(RE::BSLightingShaderMaterialBase, materialAlpha);
		MaterialPort::captures.Drain([&](std::unique_ptr<MaterialPort::HeldSnapshot>&& a_held) {
			++s.captured;
			const RE::BSShaderMaterial* material = a_held->reference;
			materialMissNoted.erase(material);
			if (!mirror.MaterialInUse(material))
				materialsUnnamed.insert(material);
			auto& entry = materialSnapshots[a_held->reference];
			if (entry.held && entry.held->sequence > a_held->sequence) {
				++s.stale;
				HandBackHeld(std::move(a_held));
				return;
			}
			if (a_held->snapshot.port == 0 && a_held->snapshot.size >= kMaterialAlpha + sizeof(float))
				alphaWritten.push_back({ material, a_held->snapshot.At<float>(kMaterialAlpha), a_held->sequence });
			// A capture equal to the held one changes no record. One whose frame-owned bytes alone moved is only counted while a feature
			// patches them every frame. Unpatched, those bytes belong to the record, so it is rewritten.
			auto change = MaterialPort::SnapshotChange::Fields;
			if (entry.held)
				change = MaterialPort::SnapshotChangeOf(entry.held->snapshot, a_held->snapshot);
			if (change == MaterialPort::SnapshotChange::Transforms && !Extensions::FrameVSVariablePatched())
				change = MaterialPort::SnapshotChange::Fields;
			if (entry.held && change == MaterialPort::SnapshotChange::Fields && entry.held->snapshot.size == a_held->snapshot.size) {
				++s.fieldsMoved;
				if (!s.fieldsMovedVtable)
					s.fieldsMovedVtable = a_held->snapshot.vtable;
				for (auto& [vtable, count] : s.fieldsMovedBy)
					if (!vtable || vtable == a_held->snapshot.vtable) {
						vtable = a_held->snapshot.vtable;
						++count;
						break;
					}
				const auto& was = entry.held->snapshot.bytes;
				const auto& now = a_held->snapshot.bytes;
				for (std::size_t w = 0; w < s.wordMoved.size() && w * 4 + 4 <= a_held->snapshot.size; ++w)
					s.wordMoved[w] += std::memcmp(was.data() + w * 4, now.data() + w * 4, 4) != 0;
			}
			if (entry.held) {
				++s.replaced;
				HandBackHeld(std::move(entry.held));
			}
			entry.held = std::move(a_held);
			if (change != MaterialPort::SnapshotChange::Fields) {
				++s.deduped;
				if (change == MaterialPort::SnapshotChange::Transforms) {
					++s.transformsOnly;
					// The frame values read the material's frame buffer, so there is nothing to follow.
					if (materialDependents.contains(material))
						++materialRecordStats.transformsWatched;
				}
				return;
			}
			if (const auto waiting = materialUncoveredJoins.find(material); waiting != materialUncoveredJoins.end()) {
				bindRetry.insert(bindRetry.end(), waiting->second.begin(), waiting->second.end());
				materialUncoveredJoins.erase(waiting);
			}
			if (entry.listed) {
				++s.relisted;
				return;
			}
			entry.listed = true;
			materialsCaptured.push_back(material);
		});
		// RaceMenu stores an overlay's alpha straight into its material with no engine setter. Its properties cache the alpha and
		// have no event of their own, so the record takes the capture's alpha and the row is sampled again.
		for (const auto& written : alphaWritten)
			for (const void* key : mirror.PropertiesOfMaterial(written.material)) {
				const auto* record = mirror.Property(key);
				// A newer record read the alpha itself.
				if (!record || record->sequence > written.sequence ||
					std::bit_cast<std::uint32_t>(record->materialAlpha) == std::bit_cast<std::uint32_t>(written.alpha))
					continue;
				SceneCapture::PropertyRecord update = *record;
				update.materialAlpha = written.alpha;
				SceneCapture::Update apply{ SceneCapture::PropertyRecord::kMaterialAlpha, std::move(update) };
				apply.sequence = written.sequence;
				mirror.Update(apply);
				MaterialWrites::NoteShading(static_cast<const RE::BSShaderProperty*>(key));
			}
	}

	void Coordinator::LetGoUnnamedMaterials(std::uint64_t a_floor)
	{
		// A capture is held while a mirror property names its material. One no property names yet is kept until every event numbered
		// before it is applied (a_floor), since such an event can name the material and bring an older capture.
		auto& s = materialSnapshotStats;
		for (const void* material : mirror.TakeMaterialsLetGo())
			materialsUnnamed.insert(static_cast<const RE::BSShaderMaterial*>(material));  // lifetime-ok: a key
		for (auto it = materialsUnnamed.begin(); it != materialsUnnamed.end();) {
			const auto held = materialSnapshots.find(*it);
			if (held == materialSnapshots.end() || mirror.MaterialInUse(*it)) {
				it = materialsUnnamed.erase(it);
				continue;
			}
			if (held->second.held && held->second.held->sequence >= a_floor) {
				++it;
				continue;
			}
			++s.aged;
			// The last reference, perhaps. A publication may still name the material as a caster's.
			if (auto& capture = held->second.held; capture && capture->reference) {
				MaterialReference reference;
				reference.Adopt(std::exchange(capture->reference, nullptr));
				ReleaseMaterial(std::move(reference));
			}
			materialSnapshots.erase(held);
			materialUncoveredJoins.erase(*it);
			it = materialsUnnamed.erase(it);
		}
	}

	void Coordinator::ApplyEvents(std::shared_ptr<EventBatch> a_batch)
	{
		// Material captures first, since an attach names materials whose captures were pushed before it.
		{
			DCLF_ZONE("CS.DCLF.Scene.MaterialCaptures");
			DrainMaterialCaptures();
		}
		auto batch = std::move(a_batch);
		BatchUnwindGuard unwindGuard(batch);

		BatchIndex index;
		ApplyMirrorEvents(*batch, index);

		// A detach forces the category refresh, since it can take a category node the signature cannot see go.
		RefreshBatchCategories(index);
		ApplyAttachDetach(index);

		{
			// Parity only. Never a live walk while a load screen is up.
			DCLF_SCENE_PART(Validate, "CS.DCLF.Scene.Validate");
			if (Policy::ValidateTrackedSlice() && !channels.loadingSeen.load(std::memory_order_acquire) &&
				std::exchange(validatedFrame, PassStamp()) != PassStamp())
				ValidateSlice(*batch);
		}
		DCLF_SCENE_PART(StructuralEvents, "CS.DCLF.Scene.StructuralEvents");
		ComponentsChannelKeys(Api::ChannelApply::BeforeStructural, *batch);
		propertyChanged.insert(propertyChanged.end(), batch->properties.begin(), batch->properties.end());
		for (auto& node : batch->nodes)
			nodeChanged.push_back(std::move(node));
		batch->nodes.clear();
		ComponentsChannelKeys(Api::ChannelApply::AfterSwitches, *batch);

		stats.tracked = static_cast<std::uint32_t>(tracked.size());
		stats.categoryNodes = static_cast<std::uint32_t>(categoryNodes.size());
		HoldLeafProperties(index);
		FollowRecordChanges();
		PrewarmLoadTextures(index);
		if (batch->oldestNs && (!unpublishedNs || batch->oldestNs < unpublishedNs)) {
			unpublishedNs = batch->oldestNs;
			unpublishedFrame = batch->oldestFrame;
		}
		materialCaptureFloor = batch->floor;
		LetGoUnnamedMaterials(batch->floor);
		{
			const auto letGo = mirror.TakeRecordsLetGo();
			PinRecords(*batch, letGo);
			ListSwitchCatchUps(*batch, letGo, mirror.TakeSwitchesSelected());
		}
		// Its events hold detached subtrees a published table may still name, so it is retired through the chain.
		if (batch->head) {
			// Its events' references go to the batch's references, in their order. The events hold no engine reference after that, so
			// their memory, a cell's teardown at once, goes on a worker.
			auto& retiring = retirement.Open();
			auto* const events = std::exchange(batch->head, nullptr);
			for (auto* event = events; event; event = event->next) {
				if (event->node)
					retiring.references.emplace_back(std::move(event->node));
				for (auto& pin : event->pins)
					retiring.references.emplace_back(std::move(pin));
				event->pins.clear();
				// The scene tree may still read a capture (TreeLane). Then the last of the two lets go of its references.
				if (event->captured.use_count() == 1) {
					for (auto& pin : event->captured->pins)
						retiring.references.emplace_back(std::move(pin));
					event->captured->pins.clear();
				}
			}
			if (events)
				retiring.plain.push_back(std::shared_ptr<SceneTracker::Event>(events, [](SceneTracker::Event* a_events) { SceneTracker::FreeEvents(a_events); }));
			batch->tail = nullptr;
			retiring.owners.push_back(std::move(batch));
		}
		// No reference is made from the pins after the apply. Let go rather than cleared, or every pass of a burst would clear the buckets again.
		batchPins = {};
		channels.categoryPinsReleased.store(categoryPinsGeneration, std::memory_order_release);
	}

	void Coordinator::RefreshBatchCategories(const BatchIndex& a_index)
	{
		DCLF_SCENE_PART(CategoryNodes, "CS.DCLF.Scene.CategoryNodes");
		RefreshCategoryNodes(a_index.sawDetach);
	}

	void Coordinator::ApplyAttachDetach(const BatchIndex& a_index)
	{
		DCLF_SCENE_PART(AttachDetach, "CS.DCLF.Scene.AttachDetach");
		// The engine moves objects between containers by detach plus attach, so a detach leaves only if nothing reattached the geometry by the batch's end.
		// Prepare the attaches' subtrees first, then merge each at its event. Event order matters only to the merges.
		auto& a = attachStats;
		a.structuralEvents += a_index.structural.size();
		std::vector<std::pair<RE::NiAVObject*, SubtreeSource>> attached;
		if (!categoryNodes.empty())
			for (const auto* event : a_index.structural)
				if (event->type == SceneTracker::EventType::Attached)
					attached.emplace_back(event->node.get(), SubtreeSource::AttachEvent);
		const std::uint32_t subtreeMode = attached.empty() ? 0 : FanoutMode(attached.size(), kSubtreeFanoutMin);
		if (!attached.empty()) {
			++fanoutStats.subtreeRounds;
			fanoutStats.subtreeRoots += attached.size();
		}
		[[maybe_unused]] const std::uint64_t mirrorWrites = mirror.Writes();
		if (subtreeMode != 0)
			PrepareSubtrees(attached, subtreeMode, subtreePreps);
		std::size_t nextPrep = 0;
		double mergeMs = 0.0;
		double ancestorMs = 0.0, serialMs = 0.0;
		for (auto* event : a_index.structural) {
			// Its subtree changed, which its plan reads.
			if (!event->ancestors.empty() && !entryTable.index.empty()) {
				const auto ancestorStart = std::chrono::steady_clock::now();
				for (const void* ancestor : event->ancestors)
					if (const auto it = entryTable.index.find(static_cast<const RE::NiAVObject*>(ancestor)); it != entryTable.index.end()) {
						entriesForced.insert(it->first);
						entriesDirty.push_back(it->first);
					}
				ancestorMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ancestorStart).count();
			}
			if (event->type == SceneTracker::EventType::Attached) {
				++stats.attachedEvents;
				if (!categoryNodes.empty()) {
					DCLF_ZONE("CS.DCLF.Scene.SubtreesMerge");
					const auto mergeStart = std::chrono::steady_clock::now();
					if (subtreeMode == 0)
						AddSubtree(event->node.get());
					else
						MergeSubtree(subtreePreps[nextPrep++]);
					const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mergeStart).count();
					if (subtreeMode == 0)
						serialMs += ms;
					else
						mergeMs += ms;
				}
			} else if (event->type == SceneTracker::EventType::Detached) {
				++stats.detachedEvents;
			}
		}
		if (subtreeMode != 0) {
			assert(nextPrep == subtreePreps.size() && mirror.Writes() == mirrorWrites);
			AddScenePartMs(ScenePart::SubtreesMerge, mergeMs);
			fanoutStats.subtreeMergeMs += mergeMs;
		}
		a.ancestorMs += ancestorMs;
		a.mergeMs += mergeMs + serialMs;
		ApplyDetaches(mirror.TakeDetachedGeometries());
	}

	void Coordinator::ApplyDetaches(const std::vector<RE::BSGeometry*>& a_detached)
	{
		DCLF_ZONE("CS.DCLF.Scene.Detaches");
		auto& a = attachStats;
		const auto detachStart = std::chrono::steady_clock::now();
		a.detachedGeometries += a_detached.size();
		// Tracked again within two frames of its detach means a detach and attach split across passes. A load's moves are not counted.
		for (auto it = erasedByDetach.begin(); it != erasedByDetach.end();)
			it = sceneFrame - it->second > 2 ? erasedByDetach.erase(it) : std::next(it);
		const bool noteSplits = !channels.loadingSeen.load(std::memory_order_acquire) && !LoadHold::Active() && !LoadHold::MenuHeld();
		for (auto* geometry : a_detached) {
			// Only a tracked geometry is known alive, so it is safe to walk up from.
			if (!tracked.contains(geometry))
				continue;
			if (FindCategoryNode(geometry, nullptr)) {
				++stats.detachMoves;
				continue;
			}
			++a.detachedErased;
			EraseTracked(geometry, "detached");
			if (noteSplits)
				erasedByDetach.insert_or_assign(geometry, sceneFrame);
		}
		a.detachMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - detachStart).count();
	}

	void Coordinator::HoldLeafProperties(const BatchIndex& a_index)
	{
		DCLF_ZONE("CS.DCLF.Scene.LeafHolds");
		const auto leafStart = std::chrono::steady_clock::now();
		for (const auto* records : a_index.leaves) {
			attachStats.leafKeys += records->geometries.size();
			for (const auto& geometry : records->geometries)
				if (const auto it = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(geometry.key))); it != tracked.end()) {
					++attachStats.leafHolds;
					HoldProperties(it->second);
					// Evaluated while the mirror had no record. A record that changed is FollowRecordChanges'.
					if (std::exchange(it->second.leafWaiting, false)) {
						it->second.candidateFrame = 0;
						pendingEvaluation.push_back(it->first);
						++leafStats.rescheduled;
					}
				}
		}
		attachStats.leafMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - leafStart).count();
	}

	namespace
	{
		// What a changed record field makes stale in the entries that read the record.
		enum RecordDependents : std::uint8_t
		{
			kNothing = 0,
			kClassification = 1u << 0,  // the entry's verdict and its pass
			kBinding = 1u << 1,         // its descriptors and slots, for a field the kept binding is not compared by (MemberBindingStands)
			kShadingRow = 1u << 2,      // the property's row and the objects' extras (MaterialWrites::NoteShading)
		};
		// By field bit, as the records number them. Every field has a line, so a new one is answered here.
		constexpr std::array<std::uint8_t, SceneCapture::GeometryRecord::kFieldCount> kGeometryFieldDependents{
			kClassification | kBinding,  // type
			kClassification,             // renderer
			kClassification,             // skin
			kClassification,             // dismember
			kClassification,             // property
			kClassification,             // alpha
			kClassification,             // layer
			kClassification | kBinding,  // extra
			kShadingRow,                 // multi-index parameters
			kNothing,                    // segments: object LOD's component has an event of its own for them
		};
		constexpr std::array<std::uint8_t, SceneCapture::PropertyRecord::kFieldCount> kPropertyFieldDependents{
			kClassification | kBinding,                // rtti, with the port
			kClassification,                           // flags
			kClassification,                           // material
			kClassification,                           // material alpha
			kClassification | kBinding,                // material other: the feature and the contributors' bits
			kClassification,                           // fade node
			kClassification,                           // emissive
			kClassification,                           // controllers
			kNothing,                                  // alpha: read each frame from the published shading
			kClassification | kBinding | kShadingRow,  // projected UV: for a material port, what it classifies by
			kShadingRow,                               // land blend
			kClassification | kBinding,                // shadow passes
		};
		static_assert(SceneCapture::GeometryRecord::kRanges == 1u << 9 && SceneCapture::PropertyRecord::kShadowPasses == 1u << 11);
	}

	void Coordinator::FollowRecordChanges()
	{
		// The mirror compares what a capture or an update wrote with what it held, so no writer has to know which of its fields an entry
		// was classified by. An entry not tracked yet, or not evaluated, reads the new record at its first evaluation.
		DCLF_ZONE("CS.DCLF.Scene.RecordChanges");
		auto follow = [&](RE::BSGeometry* a_geometry, std::uint8_t a_dependents) {
			const auto it = tracked.find(a_geometry);
			if (it == tracked.end() || !(a_dependents & kClassification))
				return;
			auto& entry = it->second;
			entry.verdict.cached = false;
			entry.candidateFrame = 0;
			if (a_dependents & kBinding) {
				entry.derived.valid = entry.layerDerived.valid = false;
				entry.membershipDerived = entry.membershipLayerDerived = {};
			}
			pendingEvaluation.push_back(a_geometry);
			++recordFollowStats.followed;
		};
		auto dependentsOf = [](const auto& a_table, std::uint32_t a_fields) {
			std::uint8_t dependents = kNothing;
			for (; a_fields; a_fields &= a_fields - 1)
				dependents |= a_table[static_cast<std::size_t>(std::countr_zero(a_fields))];
			return dependents;
		};
		for (const auto& [record, fields] : mirror.TakeChanges()) {
			++recordFollowStats.records;
			const auto [type, key] = SceneMirror::TypeOfKey(record);
			if (type == 1) {
				const std::uint8_t dependents = dependentsOf(kGeometryFieldDependents, fields);
				follow(static_cast<RE::BSGeometry*>(const_cast<void*>(key)), dependents);  // lifetime-ok: a key
				const auto* geometry = (dependents & kShadingRow) ? mirror.Geometry(key) : nullptr;
				if (geometry && geometry->property)
					MaterialWrites::NoteShading(static_cast<const RE::BSShaderProperty*>(geometry->property));  // lifetime-ok: a key
				continue;
			}
			// Any field of an alpha record is its entries' classification.
			const std::uint8_t dependents = type == 2 ? dependentsOf(kPropertyFieldDependents, fields) : kClassification;
			if (const auto* entries = (dependents & kClassification) ? propertyDependents.Find(key) : nullptr)
				for (auto* geometry : *entries)
					follow(geometry, dependents);
			if (dependents & kShadingRow)
				MaterialWrites::NoteShading(static_cast<const RE::BSShaderProperty*>(key));  // lifetime-ok: a key
		}
	}

	void Coordinator::PrewarmLoadTextures(const BatchIndex& a_index)
	{
		DCLF_ZONE("CS.DCLF.Scene.LoadPrewarm");
		auto& w = loadPrewarm;
		// Each import is kept while the load and its hold last, so the registry still has it when the bindings ask.
		w.replies.Drain([&](DCLF::GpuTextures::Reply&& a_reply) {
			if (a_reply.cookie != w.cookie)
				return;
			if (a_reply.binding.owner) {
				w.held.push_back(std::move(a_reply.binding.owner));
				++w.imported;
			} else {
				++w.rejected;
			}
		});
		if (!channels.loadingSeen.load(std::memory_order_acquire)) {
			if ((!w.held.empty() || !w.asked.empty()) && !LoadHold::Active() && !LoadHold::MenuHeld()) {
				logger::info("[DCLF] load prewarm: {} diffuse textures asked for during the load, {} imported, {} rejected; let go after the hold",
					w.requested, w.imported, w.rejected);
				w.held.clear();
				w.asked.clear();
				w.requested = w.imported = w.rejected = 0;
				++w.cookie;
			}
			return;
		}
		for (const auto* records : a_index.leaves)
			for (const auto& property : records->properties) {
				auto* view = property.diffuseHeld.get();
				if (!view || !w.asked.insert(view).second)
					continue;
				// The record holds a reference on the view, so it is alive here. The request takes its own.
				TextureStreaming::RequestBase(view);
				DCLF::GpuTextures::Get().Request(view, DCLF::GpuTextures::Tag(DCLF::GpuTextures::Source::Material), w.replies, w.cookie);
				++w.requested;
			}
	}

	void Coordinator::PrepareMirrorCaptures(const std::vector<const SceneCapture::Records*>& a_captures, std::size_t a_records)
	{
		// Copied and stamped here so the serial apply only moves records into the maps. Pure over the events' own records.
		const auto& captures = a_captures;
		const std::size_t records = a_records;
		mirrorPreps.clear();
		if (captures.empty())
			return;
		auto& a = attachStats;
		++a.mirrorBatches;
		a.mirrorCaptures += captures.size();
		a.mirrorRecords += records;
		mirrorPreps.resize(captures.size());
		const std::uint32_t frame = SceneRenderer::SceneClock::Step();
		const std::size_t jobs = captures.size() * SceneMirror::kTypes;
		auto body = [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.Scene.Mirror.PrepareShards");
			for (std::size_t j = a_begin; j < a_end; ++j)
				SceneMirror::Prepare(*captures[j / SceneMirror::kTypes], static_cast<std::uint32_t>(j % SceneMirror::kTypes), frame, mirrorPreps[j / SceneMirror::kTypes]);
		};
		DCLF_ZONE("CS.DCLF.Scene.Mirror.Prepare");
		const auto start = std::chrono::steady_clock::now();
		if (FanoutMode(records, kMirrorFanoutRecords) == 2) {
			++a.mirrorPooled;
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.Mirror.Prepare", jobs, 2, body);
		} else {
			body(0, jobs);
		}
		a.mirrorPrepareMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	}

	namespace
	{
		void ApplyMirrorAttach(SceneMirror& a_mirror, std::vector<SceneMirror::Prepared>& a_mirrorPreps, SceneTracker::Event& a_event, std::size_t& a_nextPrep)
		{
			if (a_event.captured) {
				assert(a_nextPrep < a_mirrorPreps.size());
				a_mirror.Apply(*a_event.captured, &a_mirrorPreps[a_nextPrep++]);
			} else if (a_event.node && a_mirror.Node(a_event.node.get()))
				// Its record is stale. The event holds the object, so its name is safe to read.
				a_mirror.Evict(a_event.node.get(), fmt::format("'{}' {}", a_event.node->name.c_str() ? a_event.node->name.c_str() : "",
													 const_cast<RE::NiAVObject*>(a_event.node.get())->GetRTTI() ? const_cast<RE::NiAVObject*>(a_event.node.get())->GetRTTI()->name : "?"));
		}

		void ApplyMirrorUpdate(SceneMirror& a_mirror, SceneTracker::Event& a_event, ankerl::unordered_dense::set<const void*>& a_mirrorMotionNodes,
			ankerl::unordered_dense::set<const void*>& a_mirrorSkinGeometries, std::vector<CoordinatorHidden::BatchHidden>& a_batchHidden,
			std::vector<const void*>& a_fadeChanged)
		{
			// A fade node crossing 1 or changing its door byte changes its members' synthetic pass hint, so it goes in as a property event.
			using Node = SceneCapture::NodeRecord;
			const void* fadeKey = nullptr;
			bool fadingBefore = false;
			std::uint8_t doorBefore = 0;
			if (a_event.update.fields & (Node::kFadeCurrent | Node::kFadeDoor))
				if (const auto* record = std::get_if<Node>(&a_event.update.record))
					if (const auto* before = a_mirror.Node(record->key)) {
						fadeKey = record->key;
						fadingBefore = before->currentFade < 1.0f;
						doorBefore = before->fadeDoor;
					}
			const auto* hidden = a_event.update.hiddenSite != ~0u ? std::get_if<SceneCapture::NodeRecord>(&a_event.update.record) : nullptr;
			const CoordinatorHidden::BatchHidden hiddenEvent = hidden ? CoordinatorHidden::BatchHidden{ hidden->key, a_event.update.hiddenSite, (hidden->flags & 1u) != 0, a_event.update.sequence } : CoordinatorHidden::BatchHidden{};
			// A skin update applies to every geometry on the skin. RaceMenu's overlays share their base's skin instance, so armour over a
			// painted body hides the paint's partitions too. The entries follow the records that changed (FollowRecordChanges).
			if (auto* skinUpdate = std::get_if<SceneCapture::GeometryRecord>(&a_event.update.record); skinUpdate && !skinUpdate->key && skinUpdate->skin) {
				const auto sharers = a_mirror.GeometriesOfSkin(skinUpdate->skin);
				a_mirror.UpdateTaking(a_event.update);
				for (const void* sharer : sharers)
					DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorUpdateApplied{ 1, sharer, a_event.update.fields });
				return;
			}
			const auto [type, key] = a_mirror.UpdateTaking(a_event.update);
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorUpdateApplied{ type, key, a_event.update.fields });
			// Entries named by a trait or skin input are classified again at the next delta walk, not polled every frame. So is a geometry
			// whose renderer field changed alone (Extensions::PushPaletteUnitsUpdate): its geometry slot and palette block come from its
			// palette units, which only a full write reads.
			if (key && type == 0 && (a_event.update.fields & (SceneCapture::NodeRecord::kControllers | SceneCapture::NodeRecord::kBody)))
				a_mirrorMotionNodes.insert(key);
			else if (key && type == 1 &&
					 (a_event.update.fields & (SceneCapture::GeometryRecord::kSkin | SceneCapture::GeometryRecord::kRenderer)))
				a_mirrorSkinGeometries.insert(key);
			if (hidden)
				a_batchHidden.push_back(hiddenEvent);
			if (fadeKey)
				if (const auto* after = a_mirror.Node(fadeKey); after && ((after->currentFade < 1.0f) != fadingBefore || after->fadeDoor != doorBefore))
					a_fadeChanged.push_back(fadeKey);
		}
	}

	void Coordinator::ApplyMirrorEvents(const EventBatch& a_batch, BatchIndex& a_index)
	{
		DCLF_ZONE("CS.DCLF.Scene.Mirror");
		mirror.BeginBatch(a_batch.floor);
		std::vector<const SceneCapture::Records*> captures;
		std::size_t records = 0;
		PinMirrorBatch(a_batch, captures, records);
		PrepareMirrorCaptures(captures, records);
		DCLF_ZONE_NAMED(mirrorApplyZone, "CS.DCLF.Scene.Mirror.Apply", true);
		const auto applyStart = std::chrono::steady_clock::now();
		std::size_t nextPrep = 0;
		// Taken where the kind changes, so a run of one kind costs one clock read.
		auto& attach = attachStats;
		std::size_t kind = AttachStats::kMirrorKinds;
		auto runStart = applyStart;
		auto enter = [&](std::size_t a_kind) {
			++attach.mirrorKindEvents[a_kind];
			if (a_kind == kind)
				return;
			const auto now = std::chrono::steady_clock::now();
			if (kind != AttachStats::kMirrorKinds)
				attach.mirrorKindMs[kind] += std::chrono::duration<double, std::milli>(now - runStart).count();
			kind = a_kind;
			runStart = now;
		};
		auto apply = [&](SceneTracker::Event* a_head) {
			for (auto* event = a_head; event; event = event->next) {
				if (event->type == SceneTracker::EventType::Attached || event->type == SceneTracker::EventType::Detached) {
					if (event->type == SceneTracker::EventType::Attached && event->captured)
						a_index.leaves.push_back(event->captured.get());
					if (!event->mirrorOnly) {
						a_index.structural.push_back(event);
						a_index.sawDetach |= event->type == SceneTracker::EventType::Detached;
					}
				} else if (event->type == SceneTracker::EventType::Updated && event->update.leaf) {
					a_index.leaves.push_back(event->update.leaf.get());
				}
				enter(static_cast<std::size_t>(event->type == SceneTracker::EventType::Attached ? (event->captured ? 0 : 1) :
											   event->type == SceneTracker::EventType::Detached ? 2 :
											   event->type == SceneTracker::EventType::Stacked  ? 3 :
											                                                      4));
				if (event->type == SceneTracker::EventType::Attached) {
					ApplyMirrorAttach(mirror, mirrorPreps, *event, nextPrep);
					// The parent's record takes the new child after the child's own, in this same event, so no batch parts the two.
					if (event->update.fields) {
						const void* parent = SceneMirror::TypeOf(event->update).second;
						ApplyMirrorUpdate(mirror, *event, mirrorMotionNodes, mirrorSkinGeometries, batchHidden, propertyChanged);
						if (!mirror.Node(parent))
							unparented.push_back({ event->node, parent, event->ancestors, event->update.sequence, a_batch.heldDetachRounds });
					}
				} else if (event->type == SceneTracker::EventType::Detached) {
					DetachFromMirror(event->detachedRoot, event->sequence);
				} else if (event->type == SceneTracker::EventType::Stacked) {
					// Ordered after the attaches pushed before it, such as a LOD gate's incoming blocks.
					ComponentsStacked(Api::EngineChannelId{ event->stackedChannel },
						Api::Stacked{ event->stackedToken, event->stackedPinned, event->stackedNamed, event->stampNs, event->stampFrame });
				} else {
					ApplyMirrorUpdate(mirror, *event, mirrorMotionNodes, mirrorSkinGeometries, batchHidden, propertyChanged);
				}
			}
		};
		apply(a_batch.head);
		for (const auto& [orphan, sequence] : mirror.TakeOrphans(a_batch.heldDetachRounds)) {
			++attach.orphans;
			DetachFromMirror(orphan, sequence);
		}
		ResolveUnparented(a_batch);
		if (kind != AttachStats::kMirrorKinds)
			attach.mirrorKindMs[kind] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - runStart).count();
		CountMirrorWork();
		assert(nextPrep == mirrorPreps.size());
		mirrorPreps.clear();
		attachStats.mirrorApplyMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - applyStart).count();
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorEventsApplied{ *this, std::span(a_batch.channelKeys).first(Extensions::RegisteredEngineChannels().size()) });
	}

	void Coordinator::DetachFromMirror(const void* a_root, std::uint64_t a_sequence)
	{
		const auto subtree = mirror.Below(a_root, a_sequence);
		// Must run before the records go.
		if (!rootMarks.empty())
			UnmarkDetached(a_root, subtree.nodes, a_sequence);
		mirror.Detach(a_root, subtree, a_sequence);
		attachStats.detachKeptNewer += subtree.keptNewer;
	}

	void Coordinator::ResolveUnparented(const EventBatch& a_batch)
	{
		std::erase_if(unparented, [&](Unparented& a_entry) {
			const void* root = a_entry.root.get();
			const auto* record = mirror.Node(root);
			const bool waiting = record && record->sequence == a_entry.sequence && !mirror.Node(a_entry.parent);
			if (waiting) {
				// A node above it left after the attach, and took it along.
				if (const auto sequence = mirror.LeftAfter(a_entry.ancestors, a_entry.sequence)) {
					DetachFromMirror(root, sequence);
				} else {
					// The parent's own capture may be on its way: every one numbered before the floor has been applied, and a thread between
					// the engine's attach and its hook has had two game updates to push.
					if (a_entry.sequence >= a_batch.floor || a_batch.heldDetachRounds < a_entry.round + 2)
						return false;
					const void* missing = nullptr;
					bool recorded = false;
					for (const void* ancestor : a_entry.ancestors) {
						if ((recorded = mirror.Node(ancestor) != nullptr))
							break;
						missing = ancestor;
					}
					// With nothing above it recorded, its parentless root joins the world with the next category capture.
					if (!recorded)
						return false;
					Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Unmirrored, missing);
					channels.attachRetakes.Push(AttachRetake{ std::move(a_entry.root), missing });
					return true;
				}
			}
			HandBack(std::move(a_entry.root));
			return true;
		});
	}

	void Coordinator::ListSwitchCatchUps(const EventBatch& a_batch, std::span<const void* const> a_letGo, std::span<const void* const> a_selected)
	{
		// NiSwitchNode::OnVisible brings a newly selected child up to date on the cull's thread. DCLF's culls stand in for it, so the render
		// thread does that write at frame start for the switches listed here: those whose selected child is not current as an attach brings
		// them into the world or as their selection changes, and after a load every switch in the world. Their references come from the attaches' pins, held while the mirror
		// records them.
		for (const void* key : a_letGo)
			if (const auto it = worldSwitches.find(key); it != worldSwitches.end()) {
				HandBack(std::move(it->second));
				worldSwitches.erase(it);
			}
		auto catchUp = std::make_shared<SwitchCatchUp>();
		const auto stale = [this](const void* a_key) {
			const auto* record = mirror.Node(a_key);
			return record && record->switchChild && !record->switchCurrent;
		};
		for (const auto* event = a_batch.head; event; event = event->next) {
			if (event->type != SceneTracker::EventType::Attached || !event->captured)
				continue;
			auto list = [&](const void* a_key) {
				const auto* record = mirror.Node(a_key);
				if (!record || !(record->kind & SceneCapture::kKindSwitch))
					return;
				auto it = worldSwitches.find(a_key);
				if (it == worldSwitches.end()) {
					auto* pin = PinOf(a_key);
					if (!pin) {
						Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Unpinned, a_key);
						return;
					}
					it = worldSwitches.emplace(a_key, RE::NiPointer<RE::NiAVObject>(static_cast<RE::NiAVObject*>(pin))).first;  // lifetime-ok: the attach's pin holds it
				}
				if (!event->mirrorOnly && stale(a_key))
					catchUp->push_back(it->second);
			};
			for (const auto& record : event->captured->nodes)
				if (record.kind & SceneCapture::kKindSwitch)
					list(record.key);
		}
		// One outside the world is still its loader's. Its attach lists it.
		for (const void* key : a_selected) {
			switchesSelected.insert(key);
			if (stale(key) && FindCategoryNode(static_cast<RE::NiAVObject*>(const_cast<void*>(key)), nullptr))
				if (const auto it = worldSwitches.find(key); it != worldSwitches.end())
					catchUp->push_back(it->second);
		}
		if (channels.worldCatchUpWanted.exchange(false, std::memory_order_acq_rel))
			for (const auto& [key, node] : worldSwitches)
				catchUp->push_back(node);
		if (!catchUp->empty())
			channels.switchCatchUps.Push(std::move(catchUp));
	}

	void Coordinator::PinRecords(const EventBatch& a_batch, std::span<const void* const> a_letGo)
	{
		for (const void* key : a_letGo)
			if (const auto it = recordPins.find(key); it != recordPins.end()) {
				HandBack(std::move(it->second));
				recordPins.erase(it);
			}
		// Only keys the mirror records now: one that left within the batch has no record to let go of later.
		auto keep = [&](const std::vector<RE::NiPointer<RE::NiRefObject>>& a_pins) {
			for (const auto& pin : a_pins)
				if (pin && mirror.Recorded(pin.get()))
					recordPins.try_emplace(pin.get(), pin);
		};
		for (const auto* event = a_batch.head; event; event = event->next) {
			if (event->type == SceneTracker::EventType::Attached) {
				if (event->captured) {
					keep(event->pins);
					keep(event->captured->pins);
				}
			} else if (event->type == SceneTracker::EventType::Updated && !event->pins.empty()) {
				// A leaf swap's new properties.
				keep(event->pins);
			}
		}
		referenceStats.recordPins = recordPins.size();
	}

	void Coordinator::PinMirrorBatch(const EventBatch& a_batch, std::vector<const SceneCapture::Records*>& a_captures, std::size_t& a_records)
	{
		DCLF_ZONE("CS.DCLF.Scene.Mirror.Pins");
		// The batch's pins by key are the only source of references while it applies.
		std::vector<const std::vector<RE::NiPointer<RE::NiRefObject>>*> pinned;
		std::size_t pins = 0;
		for (const auto* event = a_batch.head; event; event = event->next) {
			if (event->type == SceneTracker::EventType::Attached && event->captured) {
				const auto& captured = *event->captured;
				if (!captured.pins.empty()) {
					pinned.push_back(&captured.pins);
					pins += captured.pins.size();
				}
				a_captures.push_back(&captured);
				a_records += captured.nodes.size() + captured.geometries.size() + captured.properties.size() + captured.alphas.size();
			}
			if (!event->pins.empty()) {
				pinned.push_back(&event->pins);
				pins += event->pins.size();
			}
		}
		batchPins.clear();
		batchPins.reserve(pins);
		for (const auto* list : pinned)
			PinBatch(*list);
	}

	void Coordinator::CountMirrorWork()
	{
		auto& attach = attachStats;
		const auto work = mirror.TakeWork();
		attach.replaysSkipped += work.replaysSkipped;
		attach.replaysWalked += work.replaysWalked;
		attach.updatesKept += work.remembered;
		attach.updatesForgotten += work.forgotten;
	}

	void Coordinator::ApplySwitchesSelected(bool a_full)
	{
		if (a_full)
			switchResync = true;
		for (const void* key : switchesSelected) {
			auto* node = static_cast<RE::NiAVObject*>(const_cast<void*>(key));  // lifetime-ok: a key
			// Only the covered scene.
			if (!mirror.Node(node) || !FindCategoryNode(node, nullptr))
				continue;
			++MirrorReads().reads[static_cast<std::size_t>(MirrorRead::SwitchEvent)];
			++delta.switchChanges;
			switchesApplied.push_back(node);
			ComponentsSwitched(node);
			if (a_full)
				continue;
			ForEachMirror(mirror, node, [&](const void* a_key, const SceneCapture::NodeRecord& a_record) {
				if (a_record.kind & SceneCapture::kKindGeometry)
					if (const auto entry = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(a_key))); entry != tracked.end()) {
						Reclassify(entry->first, entry->second);
						++delta.switchReclassified;
					}
				return true;
			});
		}
		switchesSelected.clear();
	}

	void Coordinator::ApplyNodeEvent(RE::NiAVObject* a_node)
	{
		if (!a_node || !FindCategoryNode(a_node, nullptr))
			return;
		const auto* record = mirror.Node(a_node);
		// An actor's entries are placed every frame and its sun entry is never tested.
		if (Extensions::OwnerClassOf(*record).ownMotion)
			return;
		++MirrorReads().reads[static_cast<std::size_t>(MirrorRead::NodeEvent)];
		auto placedEveryFrame = [](const Tracked& a_tracked) {
			return a_tracked.perFrame && (a_tracked.lightTraits & (kTraitMoves | kTraitRootMoves));
		};
		// A root known to move is already handled by QueueRoots.
		for (const void* key = a_node; key;) {
			const auto* object = static_cast<const RE::NiAVObject*>(key);
			const auto* at = mirror.Node(key);
			key = at ? at->parent : nullptr;
			if (!rootDependents.contains(object))
				continue;
			if (const auto motion = rootMotion.find(object); motion != rootMotion.end() && motion->second)
				continue;
			ScheduleRoot(object);
		}
		ForEachMirror(mirror, a_node, [&](const void* a_key, const SceneCapture::NodeRecord& a_record) {
			if (a_record.kind & SceneCapture::kKindGeometry)
				if (const auto entry = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(a_key)));
					entry != tracked.end() && !placedEveryFrame(entry->second) && PlacementMatters(entry->second))
					Reclassify(entry->first, entry->second);
			return true;
		});
	}

	void Coordinator::ApplyMotionUpdate(const void* a_node)
	{
		// Keys only. A node the mirror no longer holds was detached with its entries.
		const auto* record = mirror.Node(a_node);
		Ineligible reason = Ineligible::None;
		bool unmirrored = false;
		if (!record || !MirrorCategoryNode(a_node, reason, unmirrored))
			return;
		if (Extensions::OwnerClassOf(*record).ownMotion)
			return;
		for (const void* key = a_node; key;) {
			const auto* at = mirror.Node(key);
			const auto* object = static_cast<const RE::NiAVObject*>(key);
			key = at ? at->parent : nullptr;
			if (rootDependents.contains(object))
				ScheduleRoot(object);
		}
		ForEachMirror(mirror, a_node, [&](const void* a_key, const SceneCapture::NodeRecord& a_record) {
			if (a_record.kind & SceneCapture::kKindGeometry)
				if (const auto entry = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(a_key))); entry != tracked.end())
					Reclassify(entry->first, entry->second);
			return true;
		});
	}

	void Coordinator::ValidateSlice(const EventBatch& a_batch)
	{
		// Missed-detach net. A slice per frame keeps the cost flat.
		if (tracked.empty())
			return;
		std::vector<RE::BSGeometry*> stale;
		// The engine is ahead of the events: a detach is held for a re-attach until the game update's capture, many passes later, and a
		// hook may still be running on another thread. So a suspect counts only once every event from before it was found is applied:
		// the batch's floor is past it and the held detaches were pushed twice (the push in progress may have missed one). One captured
		// again meanwhile has moved, and any difference now is a new one.
		const auto suspect = [this](RE::BSGeometry* a_geometry) {
			const auto* record = mirror.Node(a_geometry);
			validationSuspects.push_back({ a_geometry, record ? record->sequence : 0, SceneCapture::NextSequence(), SceneTracker::HeldDetachRounds() });
		};
		ankerl::unordered_dense::set<const RE::BSGeometry*> waiting;
		for (const auto& entry : std::exchange(validationSuspects, {})) {
			const auto it = tracked.find(entry.geometry);
			if (it == tracked.end() || FindCategoryNodeLive(entry.geometry, nullptr) == it->second.categoryNode)
				continue;
			const auto* record = mirror.Node(entry.geometry);
			if ((record ? record->sequence : 0) != entry.captured) {
				suspect(entry.geometry);
			} else if (a_batch.floor <= entry.number || a_batch.heldDetachRounds < entry.round + 2) {
				validationSuspects.push_back(entry);
			} else {
				stale.push_back(entry.geometry);
			}
			waiting.insert(entry.geometry);
		}
		const std::size_t size = tracked.size();
		const std::size_t count = std::min(kValidationSlice, size);
		for (std::size_t i = 0; i < count; ++i) {
			validationCursor = (validationCursor + 1) % size;
			auto it = tracked.begin() + static_cast<std::ptrdiff_t>(validationCursor);
			Ineligible reason = Ineligible::None;
			if (FindCategoryNodeLive(it->first, &reason) != it->second.categoryNode) {
				if (!waiting.contains(it->first))
					suspect(it->first);
			} else if (it->second.parentReason != reason) {
				it->second.parentReason = reason;
				it->second.candidateFrame = 0;
				pendingEvaluation.push_back(it->first);
			}
		}
		// What the engine shows now, so the log names the engine change that had no event. A node is named only while it is a category node.
		const auto describe = [&](RE::BSGeometry* a_geometry) {
			const auto nameOf = [](const RE::NiAVObject* a_object) { return a_object && a_object->name.c_str() ? a_object->name.c_str() : ""; };
			RE::NiNode* const was = [&]() -> RE::NiNode* { const auto it = tracked.find(a_geometry); return it != tracked.end() ? it->second.categoryNode : nullptr; }();
			std::string chain;
			const RE::NiAVObject* top = a_geometry;
			for (const auto* node = a_geometry->parent; node && chain.size() < 1024; node = node->parent) {
				chain += fmt::format(" <- '{}' {}{}", nameOf(node), fmt::ptr(node), categoryNodes.contains(const_cast<RE::NiNode*>(node)) ? " (category)" : "");
				top = node;
			}
			const auto* owner = a_geometry->GetUserData();
			for (const RE::NiAVObject* at = a_geometry; at && !owner; at = at->parent)
				owner = at->GetUserData();
			const auto* live = FindCategoryNodeLive(a_geometry, nullptr);
			return fmt::format("'{}' {} of {:08X} '{}': tracked under {}{}, now under {} '{}'; chain{}{}", nameOf(a_geometry), fmt::ptr(a_geometry),
				owner ? owner->GetFormID() : 0u, owner && owner->GetBaseObject() && owner->GetBaseObject()->GetName() ? owner->GetBaseObject()->GetName() : "",
				fmt::ptr(was), was && categoryNodes.contains(was) ? fmt::format(" '{}' (still a category node)", nameOf(was)) : std::string(" (no longer a category node)"),
				fmt::ptr(live), nameOf(live), chain, top && !top->parent ? " (top has no parent)" : "");
		};
		// A missed detach is a defect: fatal in development builds. Release counts it and drops the entry.
		for (auto* geometry : stale) {
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::SceneMismatch, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("tracked-set check: geometry {} is tracked under a category node it no longer has (a missed detach)", describe(geometry)));
			EraseTracked(geometry, "missed detach");
			++stats.validationDrops;
		}
	}


	void Coordinator::ListHiddenChain(RE::BSGeometry* a_geometry, Tracked& a_tracked)
	{
		// The chain above a tracked geometry does not change while tracked.
		if (a_tracked.hiddenChainEpoch == hiddenDependents.Epoch())
			return;
		a_tracked.hiddenChainEpoch = hiddenDependents.Epoch();
		a_tracked.hiddenChain.clear();
		// Up to but not including the category node, which thousands share.
		++MirrorReads().reads[static_cast<std::size_t>(MirrorRead::HiddenChain)];
		for (const void* key = a_geometry; key && key != a_tracked.categoryNode; key = mirror.Parent(key)) {
			const auto* object = static_cast<const RE::NiAVObject*>(key);
			a_tracked.hiddenChain.push_back(object);
			hiddenDependents.Add(object, a_geometry);
		}
	}

	void Coordinator::UnlistHiddenChain(RE::BSGeometry* a_geometry, Tracked& a_tracked)
	{
		if (std::exchange(a_tracked.hiddenChainEpoch, 0) == hiddenDependents.Epoch())
			for (const auto* object : a_tracked.hiddenChain)
				hiddenDependents.Remove(object, a_geometry);
		a_tracked.hiddenChain.clear();
	}

	void Coordinator::DrainHiddenEvents()
	{
		// Keys only. The addresses are never read.
		ankerl::unordered_dense::set<RE::BSGeometry*> announced;
		ankerl::unordered_dense::set<const void*> categoryEvents;
		auto announceMembers = [&](const void* a_category) {
			const auto* node = static_cast<const RE::NiNode*>(a_category);  // lifetime-ok: a key
			if (const auto members = categoryMembers.find(node); members != categoryMembers.end())
				for (auto* geometry : members->second)
					if (const auto entry = tracked.find(geometry); entry != tracked.end() && entry->second.categoryNode == node)
						announced.insert(geometry);
		};
		auto announceKey = [&](const void* a_key) {
			// The first-person root is toggled within every frame, so its events are skipped.
			if (categoryNodes.contains(static_cast<RE::NiNode*>(const_cast<void*>(a_key))) && !ViewRoot(a_key))
				categoryEvents.insert(a_key);
			if (const auto* dependents = hiddenDependents.Find(a_key))
				announced.insert(dependents->begin(), dependents->end());
		};
		// Nodes in the frame's capture are judged by the capture's bit. An event after the capture may be newer, as when first person hides
		// the third-person skeleton (FUN_140736150). Such a key is announced again at the first pass with a newer capture.
		const auto& globals = FrameGlobals::Current();
		if (std::exchange(verdictViewRootBits, globals.viewRootBits) != globals.viewRootBits)
			for (const auto* root : viewRoots)
				if (root)
					announceMembers(root);
		if (const void* root = globals.thirdPersonRoot; root != verdictThirdPersonRoot) {
			announceKey(verdictThirdPersonRoot);
			announceKey(root);
			verdictThirdPersonRoot = root;
		}
		for (auto it = hiddenAhead.begin(); it != hiddenAhead.end();) {
			if (it->second < globals.cullHiddenSequence) {
				announceKey(it->first);
				++stats.hiddenAheadAnnounced;
				it = hiddenAhead.erase(it);
			} else
				++it;
		}
		auto aheadOfCapture = [&](const BatchHidden& a_event) {
			if (a_event.sequence < globals.cullHiddenSequence)
				return false;
			const auto& listed = globals.cullHidden;
			const auto* object = static_cast<const RE::NiAVObject*>(a_event.key);
			const auto it = std::lower_bound(listed.begin(), listed.end(), object, [](const auto& a_entry, const RE::NiAVObject* a_object) { return a_entry.first < a_object; });
			return it != listed.end() && it->first == object && it->second != a_event.hidden;
		};
		stats.hiddenEvents += batchHidden.size();
		for (const auto& a_event : std::exchange(batchHidden, {})) {
			const void* a_key = a_event.key;
			if (aheadOfCapture(a_event)) {
				auto& sequence = hiddenAhead[a_key];
				sequence = std::max(sequence, a_event.sequence);
			}
			announceKey(a_key);
		}
		for (const void* key : categoryEvents)
			announceMembers(key);
		for (auto* geometry : announced)
			if (const auto entry = tracked.find(geometry); entry != tracked.end()) {
				auto& kept = entry->second;
				// The engine stores an actor's bits again and again, so an actor's entry is written again only for another verdict.
				if (kept.owner.everyFrame && kept.candidateFrame) {
					const auto reason = kept.candidateReason;
					const bool frameVerdict = reason == Ineligible::None || reason == Ineligible::Switch || reason == Ineligible::Hidden || reason == Ineligible::Actor;
					stats.verdictsChecked += frameVerdict ? 1u : 0u;
					if (!frameVerdict || ClassifyFrame(kept) == reason)
						continue;
				}
				kept.candidateFrame = 0;  // Reclassify, scheduled with the pending ones (DeltaWalk)
				pendingEvaluation.push_back(geometry);
				++stats.hiddenRetaken;
			}
	}
}
