// The classification on the scene lane: the category nodes, the tracked subtrees and the per-entry verdicts.

#include "Internal.h"
#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/Extensions/AncestorValues.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Views.h"
#include "Snapshot/Retire.h"
#include "Utils/Zones.h"
#include <cassert>

namespace SceneRenderer::Scene
{
	RE::NiNode* Coordinator::FindCategoryNode(RE::NiAVObject* a_object, Ineligible* a_parentReason, bool* a_unmirrored) const
	{
		Ineligible reason = Ineligible::None;
		bool unmirrored = false;
		RE::NiNode* found = MirrorCategoryNode(a_object, reason, unmirrored);
		if (a_unmirrored)
			*a_unmirrored = unmirrored;
		if (found && a_parentReason)
			*a_parentReason = reason;
		return found;
	}

	RE::NiNode* Coordinator::MirrorCategoryNode(const void* a_object, Ineligible& a_reason, bool& a_unmirrored) const
	{
		Ineligible reason = Ineligible::None;
		RE::NiNode* found = nullptr;
		bool unmirrored = false;
		const void* top = a_object;
		// It is its own category node, since members of a node above it take no part in the view's phase.
		if (ViewRoot(a_object)) {
			a_reason = Ineligible::None;
			a_unmirrored = !mirror.Node(a_object);
			return static_cast<RE::NiNode*>(const_cast<void*>(a_object));
		}
		const SceneCapture::NodeRecord* record = a_object ? mirror.Node(a_object) : nullptr;
		unmirrored = a_object && !record;
		const void* key = record ? record->parent : nullptr;
		for (std::uint32_t depth = 0; key && depth < kMaxParentDepth; ++depth) {
			auto* node = static_cast<RE::NiNode*>(const_cast<void*>(key));
			if (categoryNodes.contains(node)) {
				found = node;
				break;
			}
			const auto* parent = mirror.Node(key);
			if (!parent) {
				unmirrored = true;
				break;
			}
			reason = Eligibility::CombineParentReasons(reason, Eligibility::ParentReasonOf(*parent));
			top = key;
			key = parent->parent;
		}
		if (!found && !key && !unmirrored && top && !alwaysRenderRoots.empty())
			if (const auto it = alwaysRenderRoots.find(static_cast<const RE::NiAVObject*>(top)); it != alwaysRenderRoots.end())
				found = it->second.category;
		a_reason = reason;
		a_unmirrored = unmirrored;
		return found;
	}

	RE::NiNode* Coordinator::FindCategoryNodeLive(RE::NiAVObject* a_object) const
	{
		if (ViewRoot(a_object))
			return static_cast<RE::NiNode*>(a_object);
		const RE::NiAVObject* top = a_object;
		RE::NiNode* node = a_object ? a_object->parent : nullptr;
		for (std::uint32_t depth = 0; node && depth < kMaxParentDepth; ++depth, node = node->parent) {
			if (categoryNodes.contains(node))
				return node;
			top = node;
		}
		if (!node && top && !top->parent)
			if (const auto it = alwaysRenderRoots.find(top); it != alwaysRenderRoots.end())
				return it->second.category;
		return nullptr;
	}

	void Coordinator::TakeCategoryCapture()
	{
		// Before the drains, so the portal roots it pushed are in this pass's batch.
		if (auto taken = channels.categoryPosted.Take()) {
			// Out of the world this may hold the last references to the world's cell nodes. The engine lane lets go of them on the main thread.
			if (LeftWorld() && categoryTaken)
				Snapshot::Retire::PushOwner(std::move(categoryTaken));
			categoryTaken = std::move(*taken);
		}
	}

	void Coordinator::RefreshCategoryNodes(bool a_force)
	{
		const auto* capture = categoryTaken.get();
		if (!capture || (!a_force && capture->generation == channels.categoryAppliedGeneration.load(std::memory_order_relaxed)))
			return;
		channels.categoryAppliedGeneration.store(capture->generation, std::memory_order_release);
		// Pins are taken only at a capture's first application. A forced diff of an applied capture finds them let go of.
		if (capture->generation > categoryPinsGeneration) {
			categoryPinsGeneration = capture->generation;
			for (const auto& pin : capture->pins)
				batchPins.insert_or_assign(pin.get(), pin.get());
		}
		viewRoots = capture->viewRoots;
		const auto& current = capture->nodes;
		const auto& currentRoots = capture->roots;

		bool removedAny = false;
		for (auto* node : categoryNodes) {
			if (!current.contains(node)) {
				removedAny = true;
				break;
			}
		}
		bool removedRoot = false;
		for (const auto& [root, entry] : alwaysRenderRoots) {
			if (const auto it = currentRoots.find(root); it == currentRoots.end() || it->second.category != entry.category) {
				removedRoot = true;
				break;
			}
		}
		if (removedAny || removedRoot)
			DropRemovedCategories(*capture, removedRoot);
		std::vector<RE::NiAVObject*> addedRoots;
		for (const auto& [root, entry] : currentRoots) {
			// A root that changed its category lost its members above, as a removed one does.
			const auto known = alwaysRenderRoots.find(root);
			if ((known == alwaysRenderRoots.end() || known->second.category != entry.category) && categoryNodes.contains(entry.category))
				addedRoots.push_back(entry.object);
		}

		// Their content was attached before the cell was.
		std::vector<RE::NiNode*> added;
		for (auto* node : current) {
			if (!categoryNodes.contains(node))
				added.push_back(node);
		}
		categoryNodes = current;
		for (auto& [root, entry] : alwaysRenderRoots)
			HandBack(std::move(entry.root));
		// Copies of the capture's references, never made from a key.
		alwaysRenderRoots.clear();
		for (const auto& [root, entry] : currentRoots)
			alwaysRenderRoots.emplace(root, AlwaysRenderRoot{ entry.root, entry.category, entry.object });
		TrackAppearedCategories(added, addedRoots);
	}

	void Coordinator::DropRemovedCategories(const CategoryCapture& a_capture, bool a_removedRoot)
	{
		const auto& current = a_capture.nodes;
		const auto& currentRoots = a_capture.roots;
		std::vector<RE::BSGeometry*> stale;
		auto portalStale = [&](RE::BSGeometry* a_geometry, const RE::NiNode* a_category) {
			const void* top = a_geometry;
			const void* parent = mirror.Parent(top);
			for (; parent && parent != a_category; parent = mirror.Parent(top))
				top = parent;
			if (parent || !alwaysRenderRoots.contains(static_cast<const RE::NiAVObject*>(top)))
				return false;
			const auto it = currentRoots.find(static_cast<const RE::NiAVObject*>(top));
			return it == currentRoots.end() || it->second.category != a_category;
		};
		std::vector<const RE::NiNode*> scanned;
		for (const auto& [key, members] : categoryMembers.Lists())
			if (auto* node = static_cast<RE::NiNode*>(const_cast<void*>(key)); !current.contains(node))  // lifetime-ok: a key
				scanned.push_back(node);
		const std::size_t gone = scanned.size();
		if (a_removedRoot)
			for (const auto& [root, entry] : alwaysRenderRoots)
				if (const auto it = currentRoots.find(root); (it == currentRoots.end() || it->second.category != entry.category) && current.contains(const_cast<RE::NiNode*>(entry.category)) &&
															 std::find(scanned.begin(), scanned.end(), entry.category) == scanned.end())
					scanned.push_back(entry.category);
		for (std::size_t i = 0; i < scanned.size(); ++i) {
			const auto* members = categoryMembers.Find(scanned[i]);
			if (!members)
				continue;
			for (auto* geometry : *members) {
				const auto entry = tracked.find(geometry);
				if (entry == tracked.end() || entry->second.categoryNode != scanned[i])
					continue;
				if (i < gone || portalStale(geometry, scanned[i]))
					stale.push_back(geometry);
			}
		}
		for (auto* geometry : stale) {
			// A member the mirror still records stays attached. The world's end drops every category, and a load keeps what stays loaded, such as
			// the worldspace's LOD, so a walk of its category appearing again takes it through its record pins.
			EraseTracked(geometry);
		}
	}

	void Coordinator::TrackAppearedCategories(const std::vector<RE::NiNode*>& a_added,
		const std::vector<RE::NiAVObject*>& a_addedRoots)
	{
		const TrackSource previousSource = addSource;
		addSource = TrackSource::CategoryAppeared;
		std::vector<std::pair<RE::NiAVObject*, SubtreeSource>> walked;
		for (auto* node : a_added) {
			// From its mirror record, written by the attaches that made them. Their references come from the record pins.
			const auto* record = mirror.Node(node);
			if (!record) {
				++defects.categoryChildrenMissing;
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Unmirrored, node);
				continue;
			}
			for (const void* child : record->children)
				if (child)
					walked.emplace_back(static_cast<RE::NiAVObject*>(const_cast<void*>(child)), SubtreeSource::CategoryWalk);  // lifetime-ok: a key, taken through a pin
		}
		for (const auto& [root, entry] : alwaysRenderRoots) {
			if (std::find(a_added.begin(), a_added.end(), entry.category) != a_added.end())
				walked.emplace_back(entry.object, SubtreeSource::CategoryWalk);
		}
		for (auto* root : a_addedRoots)
			walked.emplace_back(root, SubtreeSource::CategoryWalk);
		categoryWalkOpen = true;
		AddSubtrees(walked);
		categoryWalkOpen = false;
		addSource = previousSource;
	}

	void Coordinator::UnlistCategoryMember(RE::BSGeometry* a_geometry, Tracked& a_tracked)
	{
		if (a_tracked.categoryNode)
			categoryMembers.Remove(a_tracked.categoryNode, a_geometry);
	}

	const void* Coordinator::MirrorSunEntry(const void* a_geometry) const
	{
		const auto* record = mirror.Node(a_geometry);
		const void* entry = nullptr;
		if (const void* reference = record ? record->userData : nullptr) {
			// An actor's entry is its cell's container, which the full-frustum cull never tests.
			if (record->formType != static_cast<std::uint8_t>(RE::FormType::ActorCharacter)) {
				const void* root = a_geometry;
				for (const void* node = record->parent; node;) {
					const auto* at = mirror.Node(node);
					if (!at || at->userData != reference)
						break;
					root = node;
					node = at->parent;
				}
				entry = root;
			}
		} else if (record) {
			static const REL::Relocation<const RE::NiRTTI*> multiBound{ RE::BSMultiBoundNode::Ni_RTTI };
			for (const void* node = record->parent; node;) {
				const auto* at = mirror.Node(node);
				if (!at)
					break;
				if (at->rtti == multiBound.get()) {
					entry = node;
					break;
				}
				node = at->parent;
			}
		}
		return entry;
	}

	std::int32_t Coordinator::NearestFadeNodeBsx(const SceneCapture::LeafView& a_leaf) const
	{
		const SceneCapture::NodeRecord* fadeNode = nullptr;
		for (const auto* record = a_leaf.parent; record && !fadeNode; record = record->parent ? mirror.Node(record->parent) : nullptr)
			fadeNode = (record->kind & SceneCapture::kKindFadeNode) ? record : nullptr;
		return fadeNode ? fadeNode->bsx : -1;
	}

	const void* Coordinator::AncestorKeyOf(const void* a_object) const
	{
		// The nearest key node, as Light Limit Fix's GetParentRoomNode finds it.
		for (const void* key = a_object; key;) {
			const auto* record = mirror.Node(key);
			if (!record)
				return nullptr;
			if (Api::IsAncestorKey(record->rtti))
				return key;
			key = record->parent;
		}
		return nullptr;
	}

	Coordinator::HeldKeys Coordinator::HeldKeysOf(const void* a_geometry) const
	{
		HeldKeys keys;
		const auto* record = mirror.Geometry(a_geometry);
		if (!record)
			return keys;
		keys.property = record->property;
		keys.layer = record->Layer();
		// An attach's capture pins every ancestor.
		const auto* property = record->property ? mirror.Property(record->property) : nullptr;
		keys.fadeNode = property ? property->fadeNode : nullptr;
		// The engine's empty fade node sentinel is no root.
		if (keys.fadeNode == Engine::EmptyFadeNode())
			keys.fadeNode = nullptr;
		keys.propertyPin = PinOf(keys.property);
		keys.layerPin = PinOf(keys.layer);
		keys.fadeNodePin = PinOf(keys.fadeNode);
		return keys;
	}

	void Coordinator::HoldProperties(Tracked& a_entry, const HeldKeys& a_keys)
	{
		auto hold = [&](RE::NiPointer<RE::BSShaderProperty>& a_held, const void* a_key, RE::NiRefObject* a_pin) {
			if (a_held.get() == a_key)
				return;
			auto next = FromPin<RE::BSShaderProperty>(a_pin);
			if (a_key && !next) {
				++defects.propertiesUnpinned;
				if (defects.firstProperty.empty())
					defects.firstProperty = fmt::format("property {} of geometry {}", a_key, static_cast<const void*>(a_entry.geometry.get()));
			}
			HandBack(std::move(a_held));
			a_held = std::move(next);
		};
		hold(a_entry.property, a_keys.property, a_keys.propertyPin);
		hold(a_entry.layerProperty, a_keys.layer, a_keys.layerPin);
		const void* fadeNode = a_keys.fadeNode;
		if (a_entry.fadeNodeRef.get() != fadeNode) {
			HandBack(std::move(a_entry.fadeNodeRef));
			if (fadeNode && !(a_entry.fadeNodeRef = FromPin<RE::NiAVObject>(a_keys.fadeNodePin)))
				AcquireFadeNode(a_entry, fadeNode, "a capture");
		}
	}

	bool Coordinator::AcquireFadeNode(Tracked& a_entry, const void* a_node, const char* a_path)
	{
		const auto* key = static_cast<const RE::NiAVObject*>(a_node);
		if ((a_entry.fadeNodeRef = Pinned(key)))
			return true;
		// A shared model's property names the fade node of the instance cloned last, so use that root's owner.
		if (const auto owner = rootOwners.find(key); owner != rootOwners.end() && owner->second) {
			a_entry.fadeNodeRef = owner->second;
			return true;
		}
		// An attach pins the nodes on its geometries' chains, so a pin missing there is a coverage gap. Off the chain the property names another
		// instance's node, and there is none to hold until a capture brings one.
		const auto* geometry = a_entry.geometry.get();
		bool ancestor = false;
		for (const void* at = geometry ? mirror.Parent(geometry) : nullptr; at && !ancestor; at = mirror.Parent(at))
			ancestor = at == a_node;
		if (ancestor) {
			++defects.fadeNodesUnpinned;
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::FadeNode, a_node);
			if (defects.firstFadeNode.empty()) {
				const auto* leafRecord = mirror.Node(geometry);
				const auto* nodeRecord = mirror.Node(a_node);
				defects.firstFadeNode = fmt::format("'{}' {}: fade node '{}' {} ({}{}), wanted at {}, the batch had {} pins", leafRecord ? leafRecord->name.c_str() : "",
					static_cast<const void*>(geometry), nodeRecord ? nodeRecord->name.c_str() : "", a_node,
					!nodeRecord ? "no record" : (nodeRecord->kind & SceneCapture::kKindTree) ? "a tree node" :
											(nodeRecord->kind & SceneCapture::kKindFadeNode) ? "a fade node" :
																							   "another node",
					nodeRecord && nodeRecord->userData ? ", a reference's" : "", a_path, batchPins.size());
			}
		}
		return false;
	}

	std::string Coordinator::DescribeChain(const void* a_key, const void* a_top) const
	{
		// The mirror's facts only: what is above an object may be gone, and without a pin the object too.
		std::string chain;
		std::uint32_t depth = 0;
		for (const void* key = a_key; key && depth < Engine::kMaxParentDepth; ++depth) {
			const auto* record = mirror.Node(key);
			const auto* rtti = record ? static_cast<const RE::NiRTTI*>(record->rtti) : nullptr;
			chain += fmt::format("{}{} {}", depth ? " <- " : "", rtti && rtti->name ? rtti->name : "?", key);
			if (key == a_top)
				break;
			key = record ? record->parent : nullptr;
		}
		return chain;
	}

	std::uint32_t Coordinator::OwnerFormOf(const void* a_key) const
	{
		std::uint32_t depth = 0;
		for (const void* key = a_key; key && depth < Engine::kMaxParentDepth; key = mirror.Parent(key), ++depth)
			if (const auto* record = mirror.Node(key); record && record->formID)
				return record->formID;
		return 0;
	}

	std::string Coordinator::DescribeUnpinned(const void* a_geometry, const void* a_categoryNode) const
	{
		const auto* record = mirror.Node(a_geometry);
		return fmt::format("{} under {} {} (capture {}): {}", addSource == TrackSource::CategoryAppeared ? "an appeared category's walk" : "an attach event",
			ViewRoot(a_categoryNode) ? "the view root" : "category node", a_categoryNode, record ? record->sequence : 0, DescribeChain(a_geometry, a_categoryNode));
	}

	void Coordinator::AddGeometry(RE::BSGeometry* a_geometry, RE::NiNode* a_categoryNode, Ineligible a_parentReason, GeometryPrep& a_prep)
	{
		RE::NiPointer<RE::BSGeometry> reference;
		auto it = tracked.find(a_geometry);
		if (it != tracked.end() && it->second.geometry.get() == a_geometry)
			reference = it->second.geometry;
		else
			reference = FromPin<RE::BSGeometry>(a_prep.geometryPin);
		if (!reference) {
			// Nothing holds it, because it left or a pin is missing.
			if (mirror.Node(a_geometry))
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Unpinned, a_geometry, [&] { return DescribeUnpinned(a_geometry, a_categoryNode); });
			return;
		}
		const bool inserted = it == tracked.end();
		if (inserted)
			it = tracked.try_emplace(a_geometry).first;
		trackedLayout += inserted ? 1 : 0;
		auto& entry = it->second;
		const auto* ownerReference = a_prep.ownerReference;
		const bool newOwner = !inserted && entry.ownerReference != ownerReference;
		if (newOwner) {
			ReleaseObjectSlot(entry);
			entry.ownerResolved = false;
			entry.entryClassResolved = false;
			sceneIdentity.Leave(entry.ownerReference);
		}
		if (inserted || newOwner) {
			entry.identity = sceneIdentity.Next();
			entry.groupIdentity = ownerReference ? sceneIdentity.Join(ownerReference) : entry.identity;
			entry.ownerReference = ownerReference;
		}
		// The engine moved the object to another room. The joins write it only when they evaluate the object again.
		if (entry.ancestorKey != a_prep.ancestorKey) {
			entry.ancestorKey = a_prep.ancestorKey;
			if (Api::AncestorValueOn())
				RefreshAncestorValue(entry);
			else
				entry.ancestorMapGeneration = 0;
		}
		entry.geometry = std::move(reference);
		HoldProperties(entry, a_prep.held);
		{
			const auto* head = a_prep.source;
			if (entry.sourceRef.get() != head) {
				HandBack(std::move(entry.sourceRef));
				if (head)
					entry.sourceRef = FromPin<RE::NiNode>(a_prep.sourcePin);
			}
		}
		if (entry.categoryNode != a_categoryNode) {
			if (entry.categoryNode)
				categoryMembers.Remove(entry.categoryNode, a_geometry);
			categoryMembers.Add(a_categoryNode, a_geometry);
		}
		entry.categoryNode = a_categoryNode;
		// Every tracked geometry came through an attach the mirror recorded. One without a record is a hook coverage gap.
		if (!a_prep.mirrored) {
			++defects.geometriesUnmirrored;
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Unmirrored, a_geometry);
		}
		entry.parentReason = a_parentReason;
		// The sun entry's bound now includes this one, so its other dependents are evaluated again.
		entry.candidateFrame = 0;
		{
			UnlistDependents(a_geometry, entry, true);
			entry.entryRoot = static_cast<const RE::NiAVObject*>(a_prep.sunEntry);
			if (entry.entryRoot && !OwnRoot(entry.entryRoot))
				entry.entryRoot = nullptr;
			if (entry.entryRoot) {
				rootDependents.Add(entry.entryRoot, a_geometry);
				if (const auto* rootRef = a_prep.sunEntryReference; rootRef && rootReference.try_emplace(entry.entryRoot, rootRef).second)
					referenceRoot[rootRef] = entry.entryRoot;
				entry.listedRoot = entry.entryRoot;
				dirtyRoots.push_back(entry.entryRoot);
				MarkListedRootDirty(entry.entryRoot);
			}
		}
		pendingEvaluation.push_back(a_geometry);
		if (a_prep.mark)
			ComponentsUnderMark(a_geometry, a_prep.mark);
	}

	void Coordinator::PrepareSubtreeWalk(RE::NiAVObject* a_root, SubtreeSource a_source, SubtreePrep& a_out) const
	{
		// Pure over the mirror, category nodes and portal roots, so any thread under a ShardScope. The root is a key only.
		a_out.root = a_root;
		a_out.source = a_source;
		a_out.category = nullptr;
		a_out.unmirrored = false;
		a_out.geometries.clear();
		// A cell transition may have released the subtree since the attach was queued.
		if (!a_root)
			return;
		Ineligible reasonAbove = Ineligible::None;
		a_out.category = FindCategoryNode(a_root, &reasonAbove, &a_out.unmirrored);
		if (!a_out.category)
			return;

		// The mirror may name a geometry the engine has since freed, so each reference is its capture's pin, taken at the merge.
		std::vector<std::pair<RE::BSGeometry*, Ineligible>> found;
		// What it still lacks comes with an event of its own.
		(void)MirrorSubtree(a_root, reasonAbove, found);
		a_out.geometries.resize(found.size());
		for (std::size_t i = 0; i < found.size(); ++i) {
			a_out.geometries[i].geometry = found[i].first;
			a_out.geometries[i].reason = found[i].second;
		}
	}

	void Coordinator::PrepareGeometry(RE::BSGeometry* a_geometry, Ineligible a_reason, const RE::NiNode* a_category, GeometryPrep& a_out) const
	{
		// Keys only.
		a_out = GeometryPrep{};
		a_out.geometry = a_geometry;
		a_out.reason = a_reason;
		const auto* record = mirror.Node(a_geometry);
		a_out.mirrored = record != nullptr;
		a_out.ownerReference = record && Extensions::ActorOwned(*record) ? static_cast<const RE::TESObjectREFR*>(record->userData) : nullptr;
		a_out.ancestorKey = AncestorKeyOf(a_geometry);
		const auto* g = mirror.Geometry(a_geometry);
		const auto* parent = record && record->parent ? mirror.Node(record->parent) : nullptr;
		const auto entryClass = parent && g ? Extensions::EntryClassOf(g->type, parent->kind) : Api::EntryClass::None;
		const bool held = entryClass != Api::EntryClass::None && Extensions::EntryClassRuleOf(entryClass).holdsParent;
		a_out.source = held ? static_cast<const RE::NiNode*>(record->parent) : nullptr;
		a_out.geometryPin = PinOf(a_geometry);
		a_out.sourcePin = a_out.source ? PinOf(a_out.source) : nullptr;
		a_out.held = HeldKeysOf(a_geometry);
		// Marks change only with the mirror's events, before the adds, so the parallel prepares read them as data.
		if (!rootMarks.empty())
			for (const void* key = record ? record->parent : nullptr; key;) {
				if (const auto at = rootMarks.find(key); at != rootMarks.end()) {
					a_out.mark = at->second.mark;
					break;
				}
				if (key == a_category)
					break;
				const auto* node = mirror.Node(key);
				key = node ? node->parent : nullptr;
			}
		a_out.sunEntry = MirrorSunEntry(a_geometry);
		if (a_out.sunEntry) {
			const auto* rootRecord = mirror.Node(a_out.sunEntry);
			a_out.sunEntryReference = rootRecord ? static_cast<const RE::TESObjectREFR*>(rootRecord->userData) : nullptr;
		}
	}

	void Coordinator::MergeSubtree(SubtreePrep& a_prep)
	{
		if (!a_prep.root)
			return;
		if (!a_prep.category) {
			// The attach that made the missing record had no hook, a coverage gap.
			if (a_prep.unmirrored && a_prep.source == SubtreeSource::CategoryWalk) {
				++defects.subtreesUnmirrored;
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Unmirrored, a_prep.root);
			}
			return;
		}
		for (auto& geometry : a_prep.geometries)
			AddGeometry(geometry.geometry, a_prep.category, geometry.reason, geometry);
	}

	void Coordinator::PrepareSubtrees(const std::vector<std::pair<RE::NiAVObject*, SubtreeSource>>& a_roots, bool a_parallel, std::vector<SubtreePrep>& a_out)
	{
		const std::size_t count = a_roots.size();
		a_out.resize(count);
		DCLF_ZONE("CS.DCLF.Scene.SubtreesFanout");
		auto walk = [&](std::size_t a_begin, std::size_t a_end) {
			ShardScope scope(*this, a_parallel);
			for (std::size_t i = a_begin; i < a_end; ++i)
				PrepareSubtreeWalk(a_roots[i].first, a_roots[i].second, a_out[i]);
		};
		if (a_parallel) {
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.Subtrees", count, kSubtreeGrain, walk);
		} else {
			for (std::size_t begin = 0; begin < count; begin += kSubtreeGrain)
				walk(begin, std::min(count, begin + kSubtreeGrain));
		}
		// Geometry prepares get their own chunks, so a few large attaches reach the pool though their roots are few.
		auto& index = subtreeGeometryIndex;
		index.clear();
		for (std::uint32_t p = 0; p < a_out.size(); ++p)
			if (a_out[p].category)
				for (std::uint32_t g = 0; g < a_out[p].geometries.size(); ++g)
					index.emplace_back(p, g);
		const std::size_t geometries = index.size();
		const bool pool = geometries && UsePool(geometries, kGeometryFanoutMin);
		auto body = [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.Scene.SubtreeGeometriesShards");
			ShardScope scope(*this, pool);
			for (std::size_t i = a_begin; i < a_end; ++i) {
				auto& prep = a_out[index[i].first];
				auto& geometry = prep.geometries[index[i].second];
				PrepareGeometry(geometry.geometry, geometry.reason, prep.category, geometry);
			}
		};
		if (pool) {
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.SubtreeGeometries", geometries, kGeometryGrain, body);
		} else {
			for (std::size_t begin = 0; begin < geometries; begin += kGeometryGrain)
				body(begin, std::min(geometries, begin + kGeometryGrain));
		}
	}

	void Coordinator::AddSubtrees(const std::vector<std::pair<RE::NiAVObject*, SubtreeSource>>& a_roots)
	{
		if (a_roots.empty())
			return;
		// Merges never write what a prepare reads.
		[[maybe_unused]] const std::uint64_t mirrorWrites = mirror.Writes();
		[[maybe_unused]] const std::size_t categories = categoryNodes.size();
		[[maybe_unused]] const std::size_t portalRoots = alwaysRenderRoots.size();
		PrepareSubtrees(a_roots, UsePool(a_roots.size(), kSubtreeFanoutMin), subtreePreps);
		{
			DCLF_ZONE("CS.DCLF.Scene.SubtreesMerge");
			for (auto& prep : subtreePreps)
				MergeSubtree(prep);
		}
		assert(mirror.Writes() == mirrorWrites && categoryNodes.size() == categories && alwaysRenderRoots.size() == portalRoots);
	}

	bool Coordinator::MirrorSubtree(const void* a_root, Ineligible a_reason, std::vector<std::pair<RE::BSGeometry*, Ineligible>>& a_out) const
	{
		// Switch selections were caught up at ingestion.
		return ForEachMirror(mirror, a_root, a_reason, [&](const void* a_key, const SceneCapture::NodeRecord& a_record, Ineligible a_above, Ineligible& a_below) {
			if (a_record.kind & SceneCapture::kKindGeometry)
				a_out.emplace_back(static_cast<RE::BSGeometry*>(const_cast<void*>(a_key)), a_above);
			else if (a_record.kind & SceneCapture::kKindNode)
				a_below = Eligibility::CombineParentReasons(a_above, Eligibility::ParentReasonOf(a_record));
		});
	}

	bool Coordinator::HiddenForWalk(const void* a_object, const SceneCapture::NodeRecord& a_record) const
	{
		const auto& cullHidden = FrameGlobals::Current().cullHidden;
		const auto* object = static_cast<const RE::NiAVObject*>(a_object);
		const auto it = std::lower_bound(cullHidden.begin(), cullHidden.end(), object, [](const auto& a_entry, const RE::NiAVObject* a_key) { return a_entry.first < a_key; });
		if (it != cullHidden.end() && it->first == object) {
			if (!it->second)
				return false;
			// A gated LOD block's own hide belongs to the gate, not the scene.
		} else if (!(a_record.flags & static_cast<std::uint32_t>(RE::NiAVObject::Flag::kHidden)) || mirror.Gated(a_object)) {
			return false;
		}
		// The portal graph lists some of the map's nodes too, those of the actors and the moving objects.
		const bool mapNode = categoryTaken && categoryTaken->mapHidden.contains(a_object);
		return MapHide::LeavesOut(mapNode, FrameGlobals::Current().mapHidesWorld, mapAhead.contains(a_object));
	}

	bool Coordinator::UnderMapNode(const Tracked& a_tracked) const
	{
		if (!categoryTaken || categoryTaken->mapHidden.empty())
			return false;
		const auto& nodes = categoryTaken->mapHidden;
		if (nodes.contains(a_tracked.categoryNode))
			return true;
		for (const void* key = a_tracked.geometry.get(); key && key != a_tracked.categoryNode; key = mirror.Parent(key))
			if (nodes.contains(key))
				return true;
		return false;
	}

	void Coordinator::ViewDecalForward(const Tracked& a_tracked, LightingDescriptors& a_descriptors) const
	{
		// A view root never has group 3, which is a multi-index layer's.
		const std::uint32_t group = a_descriptors.decalGroup;
		if (group != 1 && group != 2)
			return;
		const auto view = ViewRootOf(a_tracked.categoryNode);
		if (view == Api::kNoViewSet || !Extensions::ViewForwardDecals(view))
			return;
		// As LightingShaderDescriptors does for a forward key.
		a_descriptors.pixel &= ~Extensions::PortRules(a_descriptors.port).deferredPixelBit;
		a_descriptors.forward = true;
		a_descriptors.forwardBlendMode = group == 2 ? a_descriptors.decalBlendMode : 0u;
		a_descriptors.forwardDepthTest = true;
		a_descriptors.forwardDepthWrite = group == 1;
		a_descriptors.forwardDecalGroup = group;
		a_descriptors.decalGroup = 0;
		a_descriptors.decalBlendMode = 0;
		a_descriptors.decalWriteMode = 0;
	}

	bool Coordinator::RootAdmitted(const Tracked& a_tracked, std::uint8_t a_type) const
	{
		const auto root = Extensions::GeometryTypeContributionOf(a_type).categoryRoot;
		const auto* capture = categoryTaken.get();
		return capture && a_tracked.categoryNode && root.index < capture->listedRoots.size() && a_tracked.categoryNode == capture->listedRoots[root.index];
	}

	bool Coordinator::HiddenFocusCaster(const Tracked& a_tracked, Ineligible a_reason, const SceneCapture::LeafView& a_leaf) const
	{
		if (a_reason != Ineligible::Hidden || !a_leaf)
			return false;
		// A caster the focus registration builds passes for, not a volumetric-only one.
		if (ShadowCasterReject(a_leaf) != ShadowReject::None)
			return false;
		const void* key = a_tracked.geometry.get();
		std::uint32_t depth = 0;
		for (const auto* record = mirror.Node(key); record && depth < 256; key = record->parent, record = key ? mirror.Node(key) : nullptr, ++depth) {
			if (record->userData && record->actor)
				return true;
			if (key == a_tracked.categoryNode)
				break;
		}
		return false;
	}

	Ineligible Coordinator::ClassifyFrame(const Tracked& a_tracked) const
	{
		// NiSwitchNode::OnVisible culls all but the selected child, so a leaf is drawn in the frames where every switch above it selects its
		// branch. Billboard outranks Switch in parentReason, so a leaf under a billboard is tested too. A billboard alone refuses nothing: the
		// upload turns its leaves' rows, and the engine updates a particle system under one (AE 71061) before its snapshot is taken.
		const bool switches = a_tracked.parentReason != Ineligible::None;
		// The ticket's rows hide the player's third-person members (kHiddenBoundRadius), so they stay.
		const void* thirdPersonRoot = FrameGlobals::Current().thirdPersonRoot;
		const void* child = nullptr;
		const void* key = a_tracked.geometry.get();
		for (const auto* record = mirror.Node(key); record; child = key, key = record->parent, record = key ? mirror.Node(key) : nullptr) {
			// The engine toggles the first-person root's kHidden within the frame (AE 40476 at the camera switch), so the chain stops before it.
			if (ViewRootOf(key) != Api::kNoViewSet)
				break;
			if (key != thirdPersonRoot && HiddenForWalk(key, *record))
				return Ineligible::Hidden;
			if (key == a_tracked.categoryNode)
				break;
			if (switches && child && (record->kind & SceneCapture::kKindSwitch) && !SwitchSelects(*record, child))
				return Ineligible::Switch;
		}

		return Ineligible::None;
	}

}
