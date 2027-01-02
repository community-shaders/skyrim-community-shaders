// The event intake on the scene lane: CollectEvents drains every queue into the pass's batch, and ApplyEvents applies it, the mirror first.

#include "Internal.h"
#include "SceneRenderer/EngineAccess/Capture/HiddenSweep.h"
#include "SceneRenderer/EngineAccess/Capture/HiddenSweepRules.h"
#include "SceneRenderer/EngineAccess/Capture/MeshReleaseWatch.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "Utils/SoleOwner.h"
#include "Utils/Zones.h"

#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Observe/ReportEvents.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/MaterialWrites.h"

#include "TextureStreaming/Streamer.h"

#include "RenderGraph/Frame/TapErrors.h"

namespace SceneRenderer::Scene
{
	namespace
	{
		using ChannelKeys = std::array<std::vector<const void*>, Extensions::kEngineChannelSlots>;

		// A channel without a drain has its events on the scene's stack.
		void DrainChannels(ChannelKeys& a_keys)
		{
			const auto engineChannels = Extensions::RegisteredEngineChannels();
			for (std::size_t k = 0; k < engineChannels.size(); ++k)
				if (engineChannels[k].drain) {
					Api::KeySink sink(&a_keys[k]);
					engineChannels[k].drain(sink);
				}
		}
	}

	struct Coordinator::BatchIndex
	{
		std::vector<std::pair<RE::NiAVObject*, SubtreeSource>> attached;  // but for the mirror-only ones, in order
		std::vector<const SceneCapture::Records*> leaves;                 // the records of the captures and leaf updates, in order
		bool sawDetach = false;                                           // likewise
	};

	std::shared_ptr<Coordinator::EventBatch> Coordinator::CollectEvents()
	{
		DCLF_ZONE("CS.DCLF.Scene.CollectEvents");
		// Each queue is drained only to where it stands now, so a pass always ends. The frame's posts were taken before, so every event older
		// than its capture is in this batch or an earlier one.
		auto& tracker = SceneTracker::Get();
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::EventsCollecting{ *this });
		auto batch = std::make_shared<EventBatch>();
		BatchUnwindGuard unwindGuard(batch);
		batch->floor = SceneCapture::SequenceFloor();
		batch->heldDetachRounds = SceneTracker::HeldDetachRounds();
		batch->head = ChangeOrder::Drain(
			[&] {
				DrainChannels(batch->channelKeys);
				DrainPropertyEvents(batch->properties);
				DrainNodeEvents(batch->nodes);
			},
			[&] { return tracker.Drain(); });
		// A detach forces the next category capture, since it can take a category node before the signature sees its cell go.
		for (const auto* event = batch->head; event; event = event->next)
			if (event->type == SceneTracker::EventType::Detached && !event->mirrorOnly && !event->unheldExit)
				channels.categoryDetachSeen.store(true, std::memory_order_relaxed);
		return batch;
	}

	void Coordinator::HandBackHeld(std::unique_ptr<MaterialPort::HeldSnapshot>&& a_held)
	{
		if (!a_held || !a_held->reference)
			return;
		MaterialReference reference;
		reference.Adopt(std::exchange(a_held->reference, nullptr));
		Snapshot::Retire::PushOwner(std::make_shared<MaterialReference>(std::move(reference)));
	}

	namespace
	{
		/** @brief The values its properties' records cache. */
		SceneMirror::MaterialValues RecordValuesOf(const MaterialPort::HeldSnapshot& a_held)
		{
			constexpr std::size_t kMaterialAlpha = offsetof(RE::BSLightingShaderMaterialBase, materialAlpha);
			const auto& snapshot = a_held.snapshot;
			SceneMirror::MaterialValues values;
			if (snapshot.port) {
				if (Extensions::PortRules(snapshot.port).materialAlpha != ~0u)
					values.surface = { Extensions::PortMaterialAlpha(snapshot.port, snapshot.bytes.data()), false, a_held.sequence };
				return values;
			}
			if (snapshot.size >= kMaterialAlpha + sizeof(float))
				values.surface = { snapshot.At<float>(kMaterialAlpha), snapshot.emptyOverlay, a_held.sequence };
			for (std::uint32_t i = 0; i < snapshot.textureCount; ++i)
				if (snapshot.textures[i].offset == kDiffuseTextureField)
					values.diffuse = { a_held.views[i], a_held.sequence };
			return values;
		}
	}

	void Coordinator::DrainMaterialCaptures()
	{
		MaterialPort::captures.Drain([&](std::unique_ptr<MaterialPort::HeldSnapshot>&& a_held) {
			const RE::BSShaderMaterial* material = a_held->reference;
			materialMissNoted.erase(material);
			if (!mirror.MaterialInUse(material))
				materialsUnnamed.insert(material);
			auto& entry = materialSnapshots[a_held->reference];
			if (entry.held && entry.held->sequence > a_held->sequence) {
				HandBackHeld(std::move(a_held));
				return;
			}
			// RaceMenu stores an overlay's alpha straight into its material, and gives the same material another texture set. The attach that names
			// the material can still be to come, so the mirror keeps the values for it.
			mirror.WriteMaterial(material, RecordValuesOf(*a_held));
			// A capture whose frame-owned bytes alone moved rewrites nothing: the texture transforms' pool patches them every frame.
			const bool changed = !entry.held || MaterialPort::FieldsChanged(entry.held->snapshot, a_held->snapshot);
			if (entry.held)
				HandBackHeld(std::move(entry.held));
			entry.held = std::move(a_held);
			if (!changed)
				return;
			if (const auto waiting = materialUncoveredJoins.find(material); waiting != materialUncoveredJoins.end()) {
				bindRetry.insert(bindRetry.end(), waiting->second.begin(), waiting->second.end());
				materialUncoveredJoins.erase(waiting);
			}
			if (!std::exchange(entry.listed, true))
				materialsCaptured.push_back(material);
		});
	}

	void Coordinator::LetGoUnnamedMaterials(std::uint64_t a_floor)
	{
		// Held while a mirror property names its material. One that none names yet is kept until every event numbered before it is applied
		// (a_floor), since such an event can name the material and bring an older capture.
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
		BatchUnwindGuard unwindGuard(a_batch);
		EventBatch& batch = *a_batch;

		BatchIndex index;
		ApplyMirrorEvents(batch, index);
		{
			DCLF_ZONE("CS.DCLF.Scene.CategoryNodes");
			RefreshCategoryNodes(index.sawDetach);
		}
		ApplyAttachDetach(index);

		DCLF_ZONE("CS.DCLF.Scene.StructuralEvents");
		propertyChanged.insert(propertyChanged.end(), batch.properties.begin(), batch.properties.end());
		for (auto& node : batch.nodes)
			nodeChanged.push_back(std::move(node));
		batch.nodes.clear();
		ComponentsChannelKeys(batch);

		stats.tracked = static_cast<std::uint32_t>(tracked.size());
		stats.categoryNodes = static_cast<std::uint32_t>(categoryNodes.size());
		HoldLeafProperties(index);
		FollowRecordChanges();
		PrewarmLoadTextures(index);
		materialCaptureFloor = batch.floor;
		LetGoUnnamedMaterials(batch.floor);
		{
			const auto letGo = mirror.TakeRecordsLetGo();
			PinRecords(batch, letGo);
			CheckReleasedMeshes();
			ListSwitchCatchUps(batch, letGo, mirror.TakeSwitchesSelected());
		}
		// The events hold detached subtrees a published table may still name, so they are retired through the chain. They hold no engine reference
		// once theirs move to it, so their memory, a cell's teardown at once, goes on a worker.
		if (auto* const events = std::exchange(batch.head, nullptr)) {
			auto& retiring = retirement.Open();
			for (auto* event = events; event; event = event->next) {
				if (event->node)
					retiring.references.emplace_back(std::move(event->node));
				for (auto& pin : event->pins)
					retiring.references.emplace_back(std::move(pin));
				event->pins.clear();
				// The scene tree may still read a capture (TreeLane). Then the last of the two lets go of its references.
				if (Util::SoleOwner(event->captured)) {
					for (auto& pin : event->captured->pins)
						retiring.references.emplace_back(std::move(pin));
					event->captured->pins.clear();
				}
			}
			retiring.plain.push_back(std::shared_ptr<SceneTracker::Event>(events, [](SceneTracker::Event* a_events) { SceneTracker::FreeEvents(a_events); }));
		}
		// No reference is made from the pins after the apply. Let go rather than cleared, or every pass of a burst would clear the buckets again.
		batchPins = {};
		channels.categoryPinsReleased.store(categoryPinsGeneration, std::memory_order_release);
	}

	void Coordinator::ApplyAttachDetach(const BatchIndex& a_index)
	{
		DCLF_ZONE("CS.DCLF.Scene.AttachDetach");
		// The engine moves objects by detach plus attach, so a detach leaves only if nothing reattached the geometry by the batch's end.
		if (!categoryNodes.empty())
			AddSubtrees(a_index.attached);
		ApplyDetaches(mirror.TakeDetachedGeometries());
	}

	void Coordinator::ApplyDetaches(const std::vector<RE::BSGeometry*>& a_detached)
	{
		DCLF_ZONE("CS.DCLF.Scene.Detaches");
		for (auto* geometry : a_detached) {
			// Only a tracked geometry is known alive, so it is safe to walk up from.
			if (!tracked.contains(geometry))
				continue;
			if (!FindCategoryNode(geometry, nullptr))
				EraseTracked(geometry);
		}
	}

	void Coordinator::HoldLeafProperties(const BatchIndex& a_index)
	{
		DCLF_ZONE("CS.DCLF.Scene.LeafHolds");
		for (const auto* records : a_index.leaves)
			for (const auto& geometry : records->geometries)
				if (const auto it = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(geometry.key))); it != tracked.end()) {
					HoldProperties(it->second);
					// A record that changed is FollowRecordChanges'.
					if (std::exchange(it->second.leafWaiting, false)) {
						it->second.candidateFrame = 0;
						pendingEvaluation.push_back(it->first);
					}
				}
	}

	namespace
	{
		enum RecordDependents : std::uint8_t
		{
			kNothing = 0,
			kClassification = 1u << 0,  // the entry's verdict and its pass
			kBinding = 1u << 1,         // its descriptors and slots, for a field the kept binding is not compared by (MemberBindingStands)
			kShadingRow = 1u << 2,      // the property's row and the objects' extras (MaterialWrites::NoteShading)
		};
		// By field bit, as the records number them. Every field needs its line.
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
			kClassification,             // segments: the drawn ranges of object LOD
		};
		constexpr std::array<std::uint8_t, SceneCapture::PropertyRecord::kFieldCount> kPropertyFieldDependents{
			kClassification | kBinding,                // rtti, with the port
			kClassification,                           // flags
			kClassification,                           // material
			kClassification | kShadingRow,             // material alpha: also from a capture of the material, which names no property
			kClassification | kBinding,                // material other: the feature and the contributors' bits
			kClassification,                           // fade node
			kClassification,                           // emissive
			kClassification,                           // controllers
			kClassification | kBinding | kShadingRow,  // projected UV: for a material port, what it classifies by
			kShadingRow,                               // land blend
			kClassification | kBinding,                // shadow passes
			kClassification | kBinding,                // effect data: the evaluation lists the shape (ListDependents), and a block-out texture moves its host to the forward draws
			kNothing,                                  // alpha: a join reads it, and the draws read the published shading
		};
		static_assert(SceneCapture::GeometryRecord::kRanges == 1u << 9 && SceneCapture::GeometryRecord::kFieldCount == 10 && SceneCapture::PropertyRecord::kAlphaValue == 1u << 12 &&
					  SceneCapture::PropertyRecord::kFieldCount == 13);
	}

	void Coordinator::FollowRecordChanges()
	{
		// The mirror compares what a capture or an update wrote with what it held, so no writer has to know which of its fields an entry was
		// classified by. An entry not evaluated yet reads the new record at its first evaluation.
		DCLF_ZONE("CS.DCLF.Scene.RecordChanges");
		auto follow = [&](RE::BSGeometry* a_geometry, std::uint8_t a_dependents) {
			const auto it = tracked.find(a_geometry);
			if (it == tracked.end() || !(a_dependents & kClassification))
				return;
			auto& entry = it->second;
			entry.candidateFrame = 0;
			if (a_dependents & kBinding) {
				entry.derived.valid = entry.layerDerived.valid = false;
				entry.membershipDerived = entry.membershipLayerDerived = {};
			}
			pendingEvaluation.push_back(a_geometry);
		};
		auto dependentsOf = [](const auto& a_table, std::uint32_t a_fields) {
			std::uint8_t dependents = kNothing;
			for (; a_fields; a_fields &= a_fields - 1)
				dependents |= a_table[static_cast<std::size_t>(std::countr_zero(a_fields))];
			return dependents;
		};
		for (const auto& [record, fields] : mirror.TakeChanges()) {
			const auto [type, key] = SceneMirror::TypeOfKey(record);
			if (type == RecordType::Geometry) {
				const std::uint8_t dependents = dependentsOf(kGeometryFieldDependents, fields);
				follow(static_cast<RE::BSGeometry*>(const_cast<void*>(key)), dependents);  // lifetime-ok: a key
				const auto* geometry = mirror.Geometry(key);
				if (geometry && geometry->property && (dependents & kShadingRow))
					MaterialWrites::NoteShading(static_cast<const RE::BSShaderProperty*>(geometry->property));  // lifetime-ok: a key
				continue;
			}
			// Any field of an alpha record is its entries' classification.
			const std::uint8_t dependents = type == RecordType::Property ? dependentsOf(kPropertyFieldDependents, fields) : kClassification;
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
			if (a_reply.binding.owner)
				w.held.push_back(std::move(a_reply.binding.owner));
			++(a_reply.answer == Util::Answer::Never ? w.givenUp : w.imported);
		});
		if (!channels.loadingSeen.load(std::memory_order_acquire)) {
			if ((!w.held.empty() || !w.asked.empty()) && !LoadHold::Active() && !LoadHold::MenuHeld()) {
				logger::info("[DCLF] load prewarm: {} diffuse textures asked for during the load, {} imported, {} given up; let go after the hold",
					w.requested, w.imported, w.givenUp);
				w.held.clear();
				w.asked.clear();
				w.requested = w.imported = w.givenUp = 0;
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

	void Coordinator::PrepareMirrorCaptures(const std::vector<const SceneCapture::Records*>& captures, std::size_t a_records)
	{
		// Copied and stamped here so the serial apply only moves records into the maps. Pure over the events' own records.
		mirrorPreps.clear();
		if (captures.empty())
			return;
		mirrorPreps.resize(captures.size());
		const std::uint32_t frame = SceneRenderer::SceneClock::Step();
		const std::size_t jobs = captures.size() * SceneMirror::kTypes;
		auto body = [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.Scene.Mirror.PrepareShards");
			for (std::size_t j = a_begin; j < a_end; ++j)
				SceneMirror::Prepare(*captures[j / SceneMirror::kTypes], static_cast<RecordType>(j % SceneMirror::kTypes), frame, mirrorPreps[j / SceneMirror::kTypes]);
		};
		DCLF_ZONE("CS.DCLF.Scene.Mirror.Prepare");
		if (UsePool(a_records, kMirrorFanoutRecords))
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.Mirror.Prepare", jobs, 2, body);
		else
			body(0, jobs);
	}

	void Coordinator::ApplyMirrorUpdate(SceneCapture::Update& a_update)
	{
		using Node = SceneCapture::NodeRecord;
		using Geometry = SceneCapture::GeometryRecord;
		if (a_update.releasedMesh) {
			mirror.MeshReleased(a_update.releasedMesh, a_update.sequence);
			return;
		}
		// A skin update applies to every geometry on the skin. RaceMenu's overlays share their base's skin instance, so armour over a painted
		// body hides the paint's partitions too.
		if (const auto* skinUpdate = std::get_if<Geometry>(&a_update.record); skinUpdate && !skinUpdate->key && skinUpdate->skin) {
			const auto sharers = mirror.GeometriesOfSkin(skinUpdate->skin);
			mirror.UpdateTaking(a_update);
			for (const void* sharer : sharers)
				DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorUpdateApplied{ RecordType::Geometry, sharer, a_update.fields });
			return;
		}
		// A fade node crossing 1 or changing its door byte changes its members' synthetic pass.
		const void* fadeKey = nullptr;
		bool fadingBefore = false;
		std::uint8_t doorBefore = 0;
		if (const auto* node = std::get_if<Node>(&a_update.record)) {
			if (a_update.hiddenEvent)
				batchHidden.push_back({ node->key, (node->flags & 1u) != 0, a_update.sequence });
			const auto* before = (a_update.fields & (Node::kFadeCurrent | Node::kFadeDoor)) ? mirror.Node(node->key) : nullptr;
			if (before) {
				fadeKey = node->key;
				fadingBefore = before->currentFade < 1.0f;
				doorBefore = before->fadeDoor;
			}
		}
		const auto [type, key] = mirror.UpdateTaking(a_update);
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorUpdateApplied{ type, key, a_update.fields });
		// Classified again at the next delta walk, not polled every frame. So is a geometry whose renderer field changed alone
		// (Extensions::PushPaletteUnitsUpdate): only a full write reads the palette units its geometry slot and palette block come from.
		if (key && type == RecordType::Node && (a_update.fields & (Node::kControllers | Node::kBody)))
			mirrorMotionNodes.insert(key);
		else if (key && type == RecordType::Geometry && (a_update.fields & (Geometry::kSkin | Geometry::kRenderer)))
			mirrorSkinGeometries.insert(key);
		if (fadeKey)
			if (const auto* after = mirror.Node(fadeKey); after && ((after->currentFade < 1.0f) != fadingBefore || after->fadeDoor != doorBefore))
				propertyChanged.push_back(fadeKey);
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
		std::size_t nextPrep = 0;
		for (auto* event = a_batch.head; event; event = event->next) {
			switch (event->type) {
			case SceneTracker::EventType::Attached:
				if (!event->mirrorOnly)
					a_index.attached.emplace_back(event->node.get(), SubtreeSource::AttachEvent);
				if (event->captured) {
					a_index.leaves.push_back(event->captured.get());
					mirror.Apply(*event->captured, &mirrorPreps[nextPrep++]);
				} else if (auto* node = event->node.get(); node && mirror.Node(node)) {
					// Its record is stale. The event holds the object, so its name is safe to read.
					mirror.Evict(node, fmt::format("'{}' {}", node->name.c_str() ? node->name.c_str() : "", node->GetRTTI() ? node->GetRTTI()->name : "?"));
				}
				// The parent's record takes the new child after the child's own, in this same event, so no batch parts the two.
				if (event->update.fields) {
					const void* parent = SceneMirror::TypeOf(event->update).key;
					ApplyMirrorUpdate(event->update);
					if (!mirror.Node(parent))
						unparented.push_back({ event->node, parent, event->ancestors, event->update.sequence, a_batch.heldDetachRounds });
				}
				break;
			case SceneTracker::EventType::Detached:
				a_index.sawDetach |= !event->mirrorOnly;
				DetachFromMirror(event->detachedRoot, event->sequence);
				break;
			case SceneTracker::EventType::Updated:
				if (event->update.leaf)
					a_index.leaves.push_back(event->update.leaf.get());
				ApplyMirrorUpdate(event->update);
				break;
			case SceneTracker::EventType::Stacked:
				// Ordered after the attaches pushed before it, such as a LOD gate's incoming blocks.
				ComponentsStacked(Api::EngineChannelId{ event->stackedChannel },
					Api::Stacked{ event->stackedToken, event->stackedPinned, event->stackedNamed, event->stampNs });
				break;
			}
		}
		for (const auto& [orphan, sequence] : mirror.TakeOrphans(a_batch.heldDetachRounds))
			DetachFromMirror(orphan, sequence);
		ResolveUnparented(a_batch);
		ApplyHiddenSamples(a_batch.floor);
		assert(nextPrep == mirrorPreps.size());
		mirrorPreps.clear();
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::MirrorEventsApplied{ *this });
	}

	void Coordinator::DetachFromMirror(const void* a_root, std::uint64_t a_sequence)
	{
		const auto subtree = mirror.Below(a_root, a_sequence);
		// Must run before the records go.
		if (!rootMarks.empty())
			UnmarkDetached(a_root, subtree.nodes, a_sequence);
		mirror.Detach(a_root, subtree, a_sequence);
	}

	void Coordinator::ApplyHiddenSamples(std::uint64_t a_floor)
	{
		DCLF_ZONE("CS.DCLF.Scene.Mirror.HiddenSamples");
		using Node = SceneCapture::NodeRecord;
		const auto formOf = [this](const Node* a_record) {
			for (std::uint32_t depth = 0; a_record && depth < Engine::kMaxParentDepth; ++depth, a_record = mirror.Node(a_record->parent))  // lifetime-ok: the mirror's keys
				if (a_record->formID)
					return a_record->formID;
			return std::uint32_t{ 0 };
		};
		// Every event numbered below the floor is applied by now, so a store a hook reported is never taken for one nobody saw.
		const auto apply = [&](const HiddenSweep::Sample& a_sample, std::uint64_t a_sequence) {
			const auto* record = mirror.Node(a_sample.Key());
			const auto verdict = HiddenSweep::Judge(record, a_sample.Hidden(), a_sequence);
			// The asked ones come before batches that may be older.
			if (verdict == HiddenSweep::Verdict::Same)
				mirror.HiddenBitSeen(a_sample.Key(), a_sequence);
			if (verdict != HiddenSweep::Verdict::Differs)
				return false;
			HiddenSweep::NoteMismatch({ .key = a_sample.Key(), .hidden = a_sample.Hidden(), .name = record->name.c_str(), .form = formOf(record) });
			Node bit;
			bit.key = a_sample.Key();
			bit.flags = a_sample.Hidden() ? 1u : 0u;
			SceneCapture::Update update{ Node::kHidden, std::move(bit) };
			update.sequence = a_sequence;
			update.hiddenEvent = true;
			ApplyMirrorUpdate(update);
			return true;
		};
		std::vector<std::unique_ptr<HiddenSweep::Asked>> asked;
		HiddenSweep::TakeAsked(a_floor, asked);
		for (const auto& entry : asked)
			(void)apply(entry->sample, entry->sequence);
		while (auto* batch = HiddenSweep::Take(a_floor)) {
			std::uint32_t differ = 0;
			for (const auto& sample : batch->Samples())
				differ += apply(sample, batch->sequence) ? 1u : 0u;
			HiddenSweep::NoteShare(differ, batch->count);
			HiddenSweep::Return(batch);
		}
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
					// The parent's own capture may be on its way: a thread may still be between the engine's attach and its hook, which nothing here can
					// see. It gets this many game updates to push. A wrong guess is counted (Miss::Unmirrored) and only captures the attach again.
					constexpr std::uint64_t kUpdatesForAHookInFlight = 2;
					if (a_entry.sequence >= a_batch.floor || a_batch.heldDetachRounds < a_entry.round + kUpdatesForAHookInFlight)
						return false;
					const void* missing = nullptr;
					bool recorded = false;
					for (const void* ancestor : a_entry.ancestors) {
						if ((recorded = mirror.Node(ancestor) != nullptr))
							break;
						missing = ancestor;
					}
					// Its parentless root joins the world with the next category capture.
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
		// NiSwitchNode::OnVisible brings a newly selected child up to date on the cull's thread, which DCLF's culls stand in for. So the game half
		// does that write for the switches listed here: those whose selected child is not current as they attach or their selection changes, and
		// after a load every one. The attaches' pins hold them while the mirror records them.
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
			for (const auto& captured : event->captured->nodes) {
				const void* key = captured.key;
				const auto* record = (captured.kind & SceneCapture::kKindSwitch) ? mirror.Node(key) : nullptr;
				if (!record || !(record->kind & SceneCapture::kKindSwitch))
					continue;
				auto it = worldSwitches.find(key);
				if (it == worldSwitches.end()) {
					auto* pin = PinOf(key);
					if (!pin) {
						Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Unpinned, key);
						continue;
					}
					it = worldSwitches.emplace(key, RE::NiPointer<RE::NiAVObject>(static_cast<RE::NiAVObject*>(pin))).first;  // lifetime-ok: the attach's pin holds it
				}
				if (!event->mirrorOnly && stale(key))
					catchUp->push_back(it->second);
			}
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
		// One that left within the batch has no record to let go of later.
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
				keep(event->pins);
			}
		}
	}

	void Coordinator::CheckReleasedMeshes()
	{
		for (const void* key : mirror.TakeMeshHolders()) {
			const auto* record = mirror.Geometry(key);
			const auto pin = recordPins.find(key);
			if (!record || pin == recordPins.end())
				continue;
			auto* geometry = static_cast<RE::BSGeometry*>(pin->second.get());  // lifetime-ok: the record's pin holds it
			MeshReleaseWatch::NoteHolder(RE::NiPointer<RE::BSGeometry>(geometry), record->rendererData, nullptr);
		}
	}

	void Coordinator::PinMirrorBatch(const EventBatch& a_batch, std::vector<const SceneCapture::Records*>& a_captures, std::size_t& a_records)
	{
		DCLF_ZONE("CS.DCLF.Scene.Mirror.Pins");
		// The only source of references while the batch applies.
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
			for (const auto& pin : *list)
				batchPins.insert_or_assign(pin.get(), pin.get());
	}

	template <class Visit>
	void Coordinator::ForEachTrackedUnder(const void* a_node, Visit&& a_visit)
	{
		ForEachMirror(mirror, a_node, [&](const void* a_key, const SceneCapture::NodeRecord& a_record) {
			if (a_record.kind & SceneCapture::kKindGeometry)
				if (const auto it = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(a_key))); it != tracked.end())
					a_visit(it->first, it->second);
			return true;
		});
	}

	void Coordinator::ApplySwitchesSelected(bool a_full)
	{
		for (const void* key : switchesSelected) {
			auto* node = static_cast<RE::NiAVObject*>(const_cast<void*>(key));  // lifetime-ok: a key
			if (!mirror.Node(node) || !FindCategoryNode(node, nullptr))
				continue;
			ComponentsSwitched(node);
			if (!a_full)
				ForEachTrackedUnder(node, [&](RE::BSGeometry*, Tracked& a_tracked) { Reclassify(a_tracked); });
		}
		switchesSelected.clear();
	}

	void Coordinator::ApplyNodeEvent(RE::NiAVObject* a_node)
	{
		if (!a_node || !FindCategoryNode(a_node, nullptr))
			return;
		// A view root is its own category, so it passes above also when its record already went with its detach.
		const auto* record = mirror.Node(a_node);
		if (!record)
			return;
		// An actor's entries are placed every frame and its sun entry is never tested.
		if (Extensions::ActorOwned(*record))
			return;
		for (const void* key = a_node; key;) {
			const auto* object = static_cast<const RE::NiAVObject*>(key);
			const auto* at = mirror.Node(key);
			key = at ? at->parent : nullptr;
			if (!rootDependents.Find(object))
				continue;
			if (const auto motion = rootMotion.find(object); motion != rootMotion.end() && motion->second)
				continue;
			ScheduleRoot(object);
		}
		ForEachTrackedUnder(a_node, [&](RE::BSGeometry*, Tracked& a_tracked) {
			const bool placedEveryFrame = a_tracked.moverTraits & (kTraitMoves | kTraitRootMoves);
			if (!placedEveryFrame && PlacementMatters(a_tracked))
				Reclassify(a_tracked);
		});
	}

	void Coordinator::ApplyMotionUpdate(const void* a_node)
	{
		// A node the mirror no longer holds was detached with its entries.
		const auto* record = mirror.Node(a_node);
		Ineligible reason = Ineligible::None;
		bool unmirrored = false;
		if (!record || !MirrorCategoryNode(a_node, reason, unmirrored))
			return;
		if (Extensions::ActorOwned(*record))
			return;
		for (const void* key = a_node; key;) {
			const auto* at = mirror.Node(key);
			const auto* object = static_cast<const RE::NiAVObject*>(key);
			key = at ? at->parent : nullptr;
			if (rootDependents.Find(object))
				ScheduleRoot(object);
		}
		ForEachTrackedUnder(a_node, [&](RE::BSGeometry*, Tracked& a_tracked) { Reclassify(a_tracked); });
	}

	void Coordinator::ListHiddenChain(RE::BSGeometry* a_geometry, Tracked& a_tracked)
	{
		// The chain above a tracked geometry does not change while tracked.
		if (a_tracked.hiddenChainEpoch == hiddenDependents.Epoch())
			return;
		a_tracked.hiddenChainEpoch = hiddenDependents.Epoch();
		a_tracked.hiddenChain.clear();
		// Up to but not including the category node, which thousands share.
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
			if (const auto* members = categoryMembers.Find(node))
				for (auto* geometry : *members)
					if (const auto entry = tracked.find(geometry); entry != tracked.end() && entry->second.categoryNode == node)
						announced.insert(geometry);
		};
		auto announceKey = [&](const void* a_key) {
			// The first-person root is toggled within every frame.
			if (categoryNodes.contains(static_cast<RE::NiNode*>(const_cast<void*>(a_key))) && !ViewRoot(a_key))
				categoryEvents.insert(a_key);
			if (const auto* dependents = hiddenDependents.Find(a_key))
				announced.insert(dependents->begin(), dependents->end());
		};
		// Nodes in the frame's capture are judged by the capture's bit. An event after it may be newer, as when first person hides the
		// third-person skeleton (AE 40476), so such a key is announced again at the first pass with a newer capture.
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
				it = hiddenAhead.erase(it);
			} else
				++it;
		}
		// The map's value and the engine's bits are judged together: a store ahead of the value waits in mapAhead, and a moved value judges the
		// nodes that are hidden again.
		const bool mapMoved = std::exchange(verdictMapHides, globals.mapHidesWorld) != globals.mapHidesWorld;
		if (mapMoved)
			publishForced = true;  // the frames compare the publication's value with their own (ScenePublication::mapHidesWorld)
		if (categoryTaken) {
			if (std::exchange(mapNodesGeneration, categoryTaken->generation) != categoryTaken->generation) {
				for (const void* key : categoryTaken->mapHidden)
					if (!mapNodesJudged.contains(key))
						announceKey(key);
				mapNodesJudged = categoryTaken->mapHidden;
			}
			for (auto it = mapAhead.begin(); it != mapAhead.end();) {
				if (!MapHide::Ahead(it->second, globals.mapSequence)) {
					announceKey(it->first);
					it = mapAhead.erase(it);
				} else
					++it;
			}
			if (mapMoved)
				for (const void* key : categoryTaken->mapHidden)
					if (const auto* record = mirror.Node(key); record && (record->flags & static_cast<std::uint32_t>(RE::NiAVObject::Flag::kHidden)))
						announceKey(key);
		}
		auto aheadOfCapture = [&](const BatchHidden& a_event) {
			if (a_event.sequence < globals.cullHiddenSequence)
				return false;
			const auto& listed = globals.cullHidden;
			const auto* object = static_cast<const RE::NiAVObject*>(a_event.key);
			const auto it = std::lower_bound(listed.begin(), listed.end(), object, [](const auto& a_entry, const RE::NiAVObject* a_object) { return a_entry.first < a_object; });
			return it != listed.end() && it->first == object && it->second != a_event.hidden;
		};
		for (const auto& a_event : std::exchange(batchHidden, {})) {
			const void* a_key = a_event.key;
			if (categoryTaken && MapHide::Ahead(a_event.sequence, globals.mapSequence) && categoryTaken->mapHidden.contains(a_key)) {
				auto& sequence = mapAhead[a_key];
				sequence = std::max(sequence, a_event.sequence);
				continue;
			}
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
				// The engine stores an actor's bits again and again, and the map hides every cell's nodes at once. Both write an entry again only for
				// another verdict or mark.
				const bool underMap = UnderMapNode(kept);
				const bool recorded = kept.slot < tables.objects.size();
				const bool marked = recorded ? (tables.objects[kept.slot].flags & kObjectMapHidden) != 0 : underMap;
				if ((kept.actorOwned || underMap) && marked == underMap && kept.candidateFrame) {
					const auto reason = kept.candidateReason;
					const bool frameVerdict = reason == Ineligible::None || reason == Ineligible::Switch || reason == Ineligible::Hidden;
					if (!frameVerdict || ClassifyFrame(kept) == reason)
						continue;
				}
				kept.candidateFrame = 0;
				pendingEvaluation.push_back(geometry);
			}
	}
}
