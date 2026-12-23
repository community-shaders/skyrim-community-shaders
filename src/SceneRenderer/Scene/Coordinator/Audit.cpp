// Development builds: the coordinator's two-sided relations compared after a full evaluation, which makes most of them anew.
// An index that lost an entry, or a count that lost a holder, otherwise shows only as an object that stops following its events.

#include "Internal.h"

#include "RenderGraph/Frame/FrameDriver.h"

namespace SceneRenderer::Scene
{
	void Coordinator::AuditRelations() const
	{
		DCLF_ZONE("CS.DCLF.Scene.AuditRelations");
		std::uint32_t faults = 0;
		std::string first;
		const auto fault = [&](auto&& a_describe) {
			if (faults++ == 0)
				first = a_describe();
		};
		const auto nameOf = [](const RE::BSGeometry* a_geometry) { return a_geometry->name.c_str() ? a_geometry->name.c_str() : "?"; };

		// Each entry's side: what it says it is listed under names it.
		for (const auto& [geometry, entry] : tracked) {
			const auto missing = [&, held = entry.geometry.get()](const char* a_index) {
				fault([&] { return fmt::format("geometry '{}' {} is not listed in {}", nameOf(held), fmt::ptr(held), a_index); });
			};
			for (const auto& listing : entry.propertyListings)
				if (listing.key && !(propertyDependents.Current(listing) && propertyDependents.Contains(listing.key, geometry)))
					missing("the property dependents");
			if (entry.hiddenChainEpoch == hiddenDependents.Epoch()) {
				for (const auto* node : entry.hiddenChain)
					if (!hiddenDependents.Contains(node, geometry))
						missing("the hidden dependents");
			} else if (entry.candidateFrame != 0) {
				missing("the hidden dependents, though it is classified");
			}
			if (entry.listedRoot && !rootDependentsAt.contains(DependentsAt::key_type{ entry.listedRoot, geometry }))
				missing("the root dependents");
			if (entry.categoryNode && !categoryMembersAt.contains(DependentsAt::key_type{ entry.categoryNode, geometry }))
				missing("the category members");
		}

		// The indices' side: every geometry they name is tracked and says so itself.
		const auto named = [&](const char* a_index, const RE::BSGeometry* a_geometry, auto&& a_says) {
			const auto it = tracked.find(const_cast<RE::BSGeometry*>(a_geometry));
			if (it == tracked.end() || !a_says(it->second))
				fault([&] { return fmt::format("{} name geometry {}, which {}", a_index, fmt::ptr(a_geometry), it == tracked.end() ? "is not tracked" : "is not listed there itself"); });
		};
		propertyDependents.ForEach([&](const void* a_key, const RE::BSGeometry* a_geometry) {
			named("the property dependents", a_geometry, [&](const Tracked& a_entry) {
				return std::ranges::any_of(a_entry.propertyListings, [&](const auto& a_listing) { return a_listing.key == a_key && propertyDependents.Current(a_listing); });
			});
		});
		hiddenDependents.ForEach([&](const void* a_key, const RE::BSGeometry* a_geometry) {
			named("the hidden dependents", a_geometry, [&](const Tracked& a_entry) {
				return a_entry.hiddenChainEpoch == hiddenDependents.Epoch() && std::ranges::any_of(a_entry.hiddenChain, [&](const RE::NiAVObject* a_node) { return a_node == a_key; });
			});
		});
		for (const auto& listed : rootDependentsAt)
			named("the root dependents", listed.first.second, [&](const Tracked& a_entry) { return a_entry.listedRoot == listed.first.first; });
		for (const auto& listed : categoryMembersAt)
			named("the category members", listed.first.second, [&](const Tracked& a_entry) { return a_entry.categoryNode == listed.first.first; });

		// Each slot's count is the sum of its holders'.
		const auto counts = [&](const char* a_table, const org::async::SlotTable& a_slots, auto&& a_holders) {
			std::vector<std::uint32_t> held(a_slots.Size(), 0u);
			a_holders([&](const SlotReference& a_reference) {
				if (a_reference && a_slots.Alive(a_reference.slot) && a_slots.Generation(a_reference.slot) == a_reference.generation)
					++held[a_reference.slot];
			});
			for (std::uint32_t slot = 0; slot < held.size(); ++slot)
				if (a_slots.Alive(slot) && held[slot] != a_slots.References(slot))
					fault([&] { return fmt::format("{} slot {} counts {} references and has {} holders", a_table, slot, a_slots.References(slot), held[slot]); });
		};
		counts("geometry", tables.geometrySlots, [&](auto&& a_take) {
			for (const auto& object : slotReferences.object)
				a_take(object.geometry);
			for (const auto& link : slotReferences.link)
				a_take(link);
		});
		counts("pipeline", tables.pipelineSlots, [&](auto&& a_take) {
			for (const auto& object : slotReferences.object)
				a_take(object.pipeline);
			for (const auto& staged : stagedBindings)
				a_take(staged.second.pipeline);
			for (const auto& companion : fadeCompanions)
				a_take(companion);
			for (const auto& hold : hiddenHolds)
				a_take(hold.second);
		});
		counts("material", tables.materialSlots, [&](auto&& a_take) {
			for (const auto& object : slotReferences.object)
				a_take(object.material);
			for (const auto& staged : stagedBindings)
				a_take(staged.second.material);
		});

		if (faults)
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::SceneMismatch, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("relation audit after a full evaluation: {} faults; first: {}", faults, first));
	}
}
