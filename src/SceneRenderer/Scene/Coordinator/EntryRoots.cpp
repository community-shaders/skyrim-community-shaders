// The entry roots that get a verdict, and what the coordinator says of a geometry it leaves out.

#include "Internal.h"
#include "Utils/Zones.h"

#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

namespace SceneRenderer::Scene
{
	bool Coordinator::UnclaimedShader(RE::BSGeometry* a_geometry, const SceneCapture::LeafView& a_leaf) const
	{
		if (!a_leaf.property || !a_leaf.property->rtti)
			return false;
		const char* rootName = "";
		if (const auto entry = tracked.find(a_geometry); entry != tracked.end() && entry->second.categoryNode)
			if (const auto* record = mirror.Node(entry->second.categoryNode))
				rootName = record->name.c_str();
		return Extensions::ClaimedBy({ .propertyRtti = a_leaf.property->rtti, .geometryType = a_leaf.Type(), .rootName = rootName }).empty();
	}

	bool Coordinator::HiddenInMirror(const RE::BSGeometry* a_geometry) const
	{
		bool hidden = false;
		const void* key = a_geometry;
		for (const auto* record = mirror.Node(key); record && !hidden; key = record->parent, record = key ? mirror.Node(key) : nullptr)  // lifetime-ok: the mirror's records, keys
			hidden = HiddenForWalk(key, *record);
		return hidden;
	}

	Placement Coordinator::LeaveOut(const RE::BSGeometry* a_geometry, std::string_view a_reason, bool a_shadowOnly)
	{
		const auto leaf = mirror.Leaf(a_geometry);
		if (!leaf)
			return Placement::Waits("the capture of its leaf");
		const std::string_view family = a_shadowOnly ? "shadows" : "scene";
		const std::string name = fmt::format("{}' under '{}", leaf.node->name.c_str(), leaf.parent ? leaf.parent->name.c_str() : "");
		if (HiddenInMirror(a_geometry)) {
			NoteDropped(family, a_reason, name, true);
			return Placement::NotMissed("it is hidden");
		}
		return Placement::Dropped(family, a_reason, name);
	}

	Placement Coordinator::Refuse(RE::BSGeometry* a_geometry, Ineligible a_reason, bool a_shadowOnly, const char* a_cause)
	{
		if (a_reason == Ineligible::EmptyOverlay)
			return Placement::NotMissed("it shows nothing");
		// Another shader's object is its family's to draw. One with a property that no family claims is missing from the picture.
		const bool otherShader = a_reason == Ineligible::NotLightingShader || a_reason == Ineligible::WaterVariant;
		if (!Eligibility::LastingReason(a_reason) && !otherShader)
			return Placement::Waits("the change that ends the reason");
		const auto leaf = mirror.Leaf(a_geometry);
		if (!leaf)
			return Placement::Waits("the capture of its leaf");
		if (leaf.node->rtti == Api::GeometryRootClass())
			return Placement::NotMissed("what is under its own root is drawn");
		if (otherShader && !UnclaimedShader(a_geometry, leaf))
			return Placement::NotMissed("its shader's family draws it");
		return LeaveOut(a_geometry, a_cause ? a_cause : otherShader ? "no family draws its shader" :
																	  kIneligibleNames[static_cast<std::size_t>(a_reason)],
			a_shadowOnly);
	}

	void Coordinator::UpdateEntryRoots(bool a_full)
	{
		if (a_full) {
			entriesDirty.clear();
			for (const auto& [root, dependents] : rootDependents.Lists())
				entriesDirty.push_back(static_cast<const RE::NiAVObject*>(root));  // lifetime-ok: a key
			for (const auto& [root, owner] : judgedRoots)
				entriesDirty.push_back(root);
		}
		if (entriesDirty.empty())
			return;
		SortUnique(entriesDirty);
		std::vector<std::uint8_t> verdicts(entriesDirty.size(), 0);
		// Across the pool, since nothing writes the coordinator's state meanwhile.
		::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.EntryRoots.Verdicts", entriesDirty.size(), 128, [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.Scene.EntryRoots.Verdicts");
			const ShardScope scope(*this, true);
			for (std::size_t i = a_begin; i < a_end; ++i) {
				const auto* dependents = rootDependents.Find(entriesDirty[i]);
				verdicts[i] = dependents && !dependents->empty() && std::ranges::all_of(*dependents, [&](auto* a_geometry) {
					const auto entry = tracked.find(a_geometry);
					return entry != tracked.end() && Eligibility::Candidate(VerdictOf(entry->second), [&] { return mirror.Leaf(a_geometry); });
				});
			}
		});
		std::shared_ptr<EntryRoots> next;
		const auto moved = [&]() -> auto& {
			if (!next)
				next = entryRoots ? std::make_shared<EntryRoots>(*entryRoots) : std::make_shared<EntryRoots>();
			return next->roots;
		};
		for (std::size_t i = 0; i < entriesDirty.size(); ++i) {
			const auto* root = entriesDirty[i];
			const auto held = judgedRoots.find(root);
			if (!verdicts[i]) {
				if (held == judgedRoots.end())
					continue;
				moved().erase(root);
				HandBack(std::move(held->second));
				judgedRoots.erase(held);
			} else if (held == judgedRoots.end()) {
				if (auto owner = OwnedRoot(root)) {
					moved().insert(root);
					judgedRoots.emplace(root, std::move(owner));
				}
			}
		}
		entriesDirty.clear();
		if (next) {
			entryRoots = std::move(next);
			++entryRootsGeneration;
		}
	}
}
